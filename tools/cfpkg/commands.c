#ifdef __APPLE__
#define _DARWIN_C_SOURCE /* Expose struct stat timestamp fields for --watch. */
#endif
#define _POSIX_C_SOURCE 200809L

#include "commands.h"
#include "feature_query.h"

#include "cfpkg.h"
#include "manifest.h"
#include "native.h"
#include "graph.h"
#include "source.h"
#include "provider.h"
#include "provider_rust.h"
#include "sha256.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#define chdir _chdir
#define getpid _getpid
#define getcwd(buf, size) _getcwd(buf, (int)(size))
#define access(path, mode) _access(path, mode)
#define unlink _unlink
#define dup2 _dup2
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#endif
#define read(fd, buf, n) _read((fd), (buf), (unsigned int)(n))
#define write(fd, buf, n) _write((fd), (buf), (unsigned int)(n))
#define close(fd) _close(fd)
extern int _putenv_s(const char *, const char *);
#define setenv(name, value, overwrite) _putenv_s(name, value)
#define unsetenv(name) _putenv_s(name, "")
typedef int pid_t;

/* mkstemp/mkdtemp replacements: unique-name loops over _open(O_EXCL) /
 * _mkdir with a PID+rand+counter suffix substituted for the XXXXXX. */
static int win_unique_name(char *tmpl) {
    static unsigned int counter = 0;
    char *x = strstr(tmpl, "XXXXXX");
    if (!x) return -1;
    snprintf(x, 7, "%06u", (unsigned int)((unsigned int)getpid() * 2654435761u +
                                          rand() * 40503u + (++counter) * 99991u) %
                               1000000u);
    return 0;
}

static int win_mkstemp(char *tmpl) {
    for (int attempt = 0; attempt < 64; attempt++) {
        if (win_unique_name(tmpl) != 0) return -1;
        int fd = _open(tmpl, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, 0600);
        if (fd >= 0) return fd;
    }
    return -1;
}

static char *win_mkdtemp(char *tmpl) {
    for (int attempt = 0; attempt < 64; attempt++) {
        if (win_unique_name(tmpl) != 0) return NULL;
        if (_mkdir(tmpl) == 0) return tmpl;
    }
    return NULL;
}

static int win_nanosleep(const struct timespec *req, struct timespec *rem) {
    extern void Sleep(unsigned long);
    (void)rem;
    Sleep((unsigned long)(req->tv_sec * 1000 + req->tv_nsec / 1000000));
    return 0;
}
#define nanosleep win_nanosleep

static int win_dprintf(int fd, const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return n;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return _write(fd, buf, (unsigned int)n) == n ? n : -1;
}
#define dprintf win_dprintf

#define mkstemp win_mkstemp
#define mkdtemp win_mkdtemp
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

static const char *const new_help =
    "Usage: cfpkg new [options] <path>\n"
    "\n"
    "Create a new package directory with cfpkg.toml and a starter source.\n"
    "\n"
    "Options:\n"
    "  --lib              Create a library package (default: binary)\n"
    "  --bin              Create a binary package\n"
    "  --name <name>      Override the package name\n"
    "  --workspace        Create a virtual workspace directory\n"
    "  --lang <language>  Choose package language or alias (default: rust)\n"
    "  -h, --help         Show this help\n";

static const char *const init_help =
    "Usage: cfpkg init [options] [path]\n"
    "\n"
    "Create cfpkg.toml and a starter source in an existing directory (default: .).\n"
    "Existing source files are left untouched.\n"
    "\n"
    "Options:\n"
    "  --lib              Create a library package (default: binary)\n"
    "  --bin              Create a binary package\n"
    "  --name <name>      Override the package name\n"
    "  --workspace        Initialize a virtual workspace\n"
    "  --lang <language>  Choose package language or alias (default: rust)\n"
    "  -h, --help         Show this help\n";

static const char *const build_help =
    "Usage: cfpkg build [options]\n"
    "\n"
    "Build the package in the current directory or nearest parent.\n"
    "\n"
    "Options:\n"
    "  --profile <name>   Build with profile <name> (default: dev)\n"
    "  -r, --release      Shorthand for --profile release\n"
    "  --target <name>    Build target (default: host)\n"
    "  --bin <name>       Build only the named binary target\n"
    "  --lib              Build only the library target\n"
    "  --workspace        Build all workspace members\n"
    "  --watch            Rebuild when package inputs change\n"
    "  -j, --jobs N       Parallel jobs for Rust/cc builds (-j uses CPU count)\n"
    "  --dry-run          Print pending cc commands without building\n"
    "  --explain          Show why cc actions need rebuilding\n"
    "  --compile-commands Write compile_commands.json for cc builds\n"
    "  -f, --features <list>  Enable comma- or space-separated features\n"
    "  --no-features <list>  Disable named features (native cc)\n"
    "  -n, --no-default-features Disable the default feature set\n"
    "  -nf <list>                Combine -n and -f <list>\n"
    "  --all-features     Enable every feature\n"
    "  --cfabric <path>   Path to the cfabric executable\n"
    "  -h, --help         Show this help\n";

static const char *const run_help =
    "Usage: cfpkg run [options] [-- <program args>...]\n"
    "\n"
    "Build the package and run the resulting executable.\n"
    "\n"
    "Options:\n"
    "  --profile <name>   Build with profile <name> (default: dev)\n"
    "  -r, --release      Shorthand for --profile release\n"
    "  --target <name>    Build target (default: host)\n"
    "  --bin <name>       Run the named binary target\n"
    "  --lib              Select the library target (cannot be run)\n"
    "  --workspace        Select across all workspace members\n"
    "  -f, --features <list>  Enable comma- or space-separated features\n"
    "  --no-features <list>  Disable named features (native cc)\n"
    "  -n, --no-default-features Disable the default feature set\n"
    "  -nf <list>                Combine -n and -f <list>\n"
    "  --all-features     Enable every feature\n"
    "  --cfabric <path>   Path to the cfabric executable\n"
    "  -h, --help         Show this help\n"
    "\n"
    "Arguments after -- are passed to the program.\n";

static const char *const clean_help =
    "Usage: cfpkg clean\n"
    "\n"
    "Remove the package's target directory.\n";

static const char *const check_help =
    "Usage: cfpkg check [options]\n"
    "\n"
    "Type-check the package without emitting an executable.\n"
    "\n"
    "Options:\n"
    "  --profile <name>        Use profile <name> (default: dev)\n"
    "  -r, --release           Shorthand for --profile release\n"
    "  --target <name>         Target name (default: host)\n"
    "  --bin <name>            Check only the named binary target\n"
    "  --lib                   Check only the library target\n"
    "  --workspace             Check all workspace members\n"
    "  -f, --features <list>       Enable comma- or space-separated features\n"
    "  -n, --no-default-features   Disable the default feature set\n"
    "  -nf <list>                Combine -n and -f <list>\n"
    "  --no-features <list>    Disable named features (native cc)\n"
    "  --all-features          Enable every feature\n"
    "  --cfabric <path>        Path to the cfabric executable\n"
    "  --assume-deps-checked   Reuse dependency check cache across cfabric changes\n"
    "  --unit <id>             Check only the named package/unit (frontend-defined)\n"
    "  --file <path>           Check only sources matching path substring\n"
    "  --symbol <name>         Check only symbols matching substring\n"
    "  --stop-after <stage>    Stop after parse|resolve|check|lower|codegen|emit\n"
    "  --diag-format <fmt>     Diagnostic format: human (default) or jsonl\n"
    "  --max-errors <n>        Maximum diagnostics before stopping\n"
    "  --recover-check         Continue after recoverable semantic errors (opt-in)\n"
    "  --trace-unit <substr>   Emit opt-in stage trace lines for matching units\n"
    "  --probe-unit <substr>   Emit opt-in stage probe lines for matching units\n"
    "  --probe-file <substr>   Emit opt-in stage probe lines for matching files\n"
    "  --trace-resolution      Trace method/function/associated-item resolution\n"
    "  --no-cache              Disable cfpkg check/object cache for this run\n"
    "  -h, --help              Show this help\n";

static const char *const test_help =
    "Usage: cfpkg test [options]\n"
    "\n"
    "Build and run the package's #[test] functions on the host target.\n"
    "\n"
    "Options:\n"
    "  --profile <name>        Use profile <name> (default: dev)\n"
    "  -r, --release           Shorthand for --profile release\n"
    "  --bin <name>            Test only the named binary target\n"
    "  --lib                   Test only the library target\n"
    "  --workspace             Test all workspace members\n"
    "  -f, --features <list>       Enable comma- or space-separated features\n"
    "  -n, --no-default-features   Disable the default feature set\n"
    "  -nf <list>                Combine -n and -f <list>\n"
    "  --no-features <list>    Disable named features (native cc)\n"
    "  --all-features          Enable every feature\n"
    "  --cfabric <path>        Path to the cfabric executable\n"
    "  --list                  List tests without running them\n"
    "  --no-run                Build test binaries without running them\n"
    "  <pattern>               Run only tests matching substring or * ? glob\n"
    "  -h, --help              Show this help\n";

static const char *const manifest_template_source =
    "fn main() -> i32 {\n"
    "    println!(\"Hello, world!\");\n"
    "    0\n"
    "}\n";

static void errorf(const char *fmt, ...) {
    fputs("cfpkg: error: ", stderr);
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
}

/* Restore a working directory saved around a scoped chdir(). glibc marks
 * chdir() warn_unused_result, and a failed restore would resolve later
 * relative paths against the wrong directory. */
static int restore_cwd(const char *cwd, char *error, size_t error_size) {
    if (chdir(cwd) != 0) {
        if (error && error_size)
            snprintf(error, error_size, "cannot restore working directory: %s",
                     strerror(errno));
        return -1;
    }
    return 0;
}

static char *dup_text(const char *text, size_t length) {
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    if (length) memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static char *join_path(const char *left, const char *right) {
    size_t left_len = strlen(left);
    size_t right_len = strlen(right);
    int slash = left_len > 0 && left[left_len - 1] != '/';
    char *joined = (char *)malloc(left_len + (size_t)slash + right_len + 1);
    if (!joined) return NULL;
    memcpy(joined, left, left_len);
    size_t offset = left_len;
    if (slash) joined[offset++] = '/';
    memcpy(joined + offset, right, right_len + 1);
    return joined;
}

static char *package_manifest_path(const char *dir) {
    const char *name = cfpkg_manifest_name(dir);
    char *path = join_path(dir, name);
    if (path && !cfpkg_is_regular_file(path) && !strcmp(name, "cfpkg.toml")) {
        char *cargo = join_path(dir, "Cargo.toml");
        if (cargo && cfpkg_is_regular_file(cargo)) {
            free(path);
            return cargo;
        }
        free(cargo);
    }
    return path;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int manifest_template(char *buffer, size_t size, const char *name,
                             const char *language, const char *kind) {
    int written = snprintf(buffer, size,
                           "[package]\n"
                           "name = \"%s\"\n"
                           "version = \"0.1.0\"\n"
                           "language = \"%s\"\n"
                           "kind = \"%s\"\n",
                           name, language, kind);
    return written > 0 && (size_t)written < size;
}

static const char *const lib_template_source =
    "pub fn add(left: i32, right: i32) -> i32 {\n"
    "    left + right\n"
    "}\n"
    "\n"
    "#[test]\n"
    "fn it_works() {\n"
    "    assert_eq!(add(2, 2), 4);\n"
    "}\n";

static const char *const workspace_template_manifest =
    "[workspace]\n"
    "members = [\"crates/*\"]\n";

typedef struct {
    const char *path;
    const char *name;
    const char *lang;
    int lib;
    int bin;
    int workspace;
    int help;
} ScaffoldOptions;

static int parse_scaffold_options(int argc, char **argv,
                                  ScaffoldOptions *opts) {
    memset(opts, 0, sizeof(*opts));
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            opts->help = 1;
            return 0;
        }
        if (!strcmp(arg, "--lib")) {
            opts->lib = 1;
            continue;
        }
        if (!strcmp(arg, "--bin")) {
            opts->bin = 1;
            continue;
        }
        if (!strcmp(arg, "--workspace")) {
            opts->workspace = 1;
            continue;
        }
        if (!strcmp(arg, "--name")) {
            if (i + 1 >= argc) {
                errorf("--name requires a package name");
                return -1;
            }
            opts->name = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--name=", 7)) {
            if (!arg[7]) {
                errorf("--name requires a package name");
                return -1;
            }
            opts->name = arg + 7;
            continue;
        }
        if (!strcmp(arg, "--lang")) {
            if (i + 1 >= argc) {
                errorf("--lang requires a language name");
                return -1;
            }
            opts->lang = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--lang=", 7)) {
            if (!arg[7]) {
                errorf("--lang requires a language name");
                return -1;
            }
            opts->lang = arg + 7;
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return -1;
        }
        if (opts->path) {
            errorf("unexpected argument '%s'", arg);
            return -1;
        }
        opts->path = arg;
    }
    if (opts->lib && opts->bin) {
        errorf("--lib cannot be combined with --bin");
        return -1;
    }
    if (opts->workspace &&
        (opts->lib || opts->bin || opts->name || opts->lang)) {
        errorf("--workspace cannot be combined with --lib, --bin, --name or --lang");
        return -1;
    }
    if (opts->lang && !cfpkg_provider_find(opts->lang)) {
        errorf("unsupported language '%s'", opts->lang);
        return -1;
    }
    if (opts->lang && opts->lib && !cfpkg_provider_find(opts->lang)->lib_template) {
        errorf("no library scaffold for '%s'; write the library source and manifest explicitly", opts->lang);
        return -1;
    }
    if (opts->name && !cfpkg_valid_package_name(opts->name)) {
        errorf("invalid package name '%s' (expected 1-64 characters: letters, digits, '_' or '-', not starting with '-')",
               opts->name);
        return -1;
    }
    return 0;
}

static int write_scaffold_manifest(const char *dir, const char *name,
                                   const char *language, const char *kind,
                                   const char *source_name,
                                   const char *source_text, int preserve_source,
                                   char *error, size_t error_size) {
    char *manifest_path = package_manifest_path(dir);
    char *src_dir = join_path(dir, "src");
    char *source_path = src_dir ? join_path(src_dir, source_name) : NULL;
    if (!manifest_path || !src_dir || !source_path) {
        snprintf(error, error_size, "out of memory");
        free(manifest_path);
        free(src_dir);
        free(source_path);
        return -1;
    }
    char manifest[256];
    if (!manifest_template(manifest, sizeof(manifest), name, language, kind)) {
        snprintf(error, error_size, "package name is too long");
        free(manifest_path);
        free(src_dir);
        free(source_path);
        return -1;
    }
    if (cfpkg_mkdir_p(src_dir, error, error_size) != 0 ||
        cfpkg_write_file(manifest_path, manifest, strlen(manifest), error,
                         error_size) != 0) {
        free(manifest_path);
        free(src_dir);
        free(source_path);
        return -1;
    }
    int status = 0;
    if (preserve_source && cfpkg_path_exists(source_path)) {
        if (!cfpkg_is_regular_file(source_path)) {
            snprintf(error, error_size,
                     "'%s' exists and is not a regular file", source_path);
            status = -1;
        }
    } else if (cfpkg_write_file(source_path, source_text, strlen(source_text),
                                error, error_size) != 0) {
        status = -1;
    }
    free(manifest_path);
    free(src_dir);
    free(source_path);
    return status;
}

int cfpkg_cmd_new(int argc, char **argv) {
    ScaffoldOptions opts;
    if (parse_scaffold_options(argc, argv, &opts) != 0) return 2;
    if (opts.help) {
        fputs(new_help, stdout);
        return 0;
    }
    if (!opts.path) {
        errorf("missing package path (usage: cfpkg new [options] <path>)");
        return 2;
    }
    size_t path_len = strlen(opts.path);
    while (path_len > 1 && opts.path[path_len - 1] == '/') path_len--;
    char *dir = dup_text(opts.path, path_len);
    if (!dir) {
        errorf("out of memory");
        return 1;
    }
    if (cfpkg_path_exists(dir)) {
        errorf("path '%s' already exists", dir);
        free(dir);
        return 1;
    }
    if (opts.workspace) {
        char error[512];
        if (cfpkg_mkdir_p(dir, error, sizeof(error)) != 0) {
            errorf("%s", error);
            free(dir);
            return 1;
        }
        char *manifest_path = package_manifest_path(dir);
        char *crates_dir = join_path(dir, "crates");
        int status = 0;
        if (!manifest_path || !crates_dir ||
            cfpkg_mkdir_p(crates_dir, error, sizeof(error)) != 0 ||
            cfpkg_write_file(manifest_path, workspace_template_manifest,
                             strlen(workspace_template_manifest), error,
                             sizeof(error)) != 0) {
            errorf("%s", manifest_path && crates_dir ? error : "out of memory");
            status = 1;
        } else {
            printf("Created workspace at %s\n", dir);
        }
        free(manifest_path);
        free(crates_dir);
        free(dir);
        return status;
    }
    const char *name = opts.name ? opts.name : base_name(dir);
    if (!cfpkg_valid_package_name(name)) {
        errorf("invalid package name '%s' (expected 1-64 characters: letters, digits, '_' or '-', not starting with '-')",
               name);
        free(dir);
        return 1;
    }
    char error[512];
    if (cfpkg_mkdir_p(dir, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(dir);
        return 1;
    }
    int is_lib = opts.lib;
    const char *language = opts.lang ? opts.lang : "rust";
    const CfPkgProvider *provider = cfpkg_provider_find(language);
    const char *kind = is_lib ? "lib" : "bin";
    const char *source_name = is_lib ? (provider && provider->default_lib_path ? base_name(provider->default_lib_path) : "lib.rs")
                                     : (provider && provider->default_bin_path ? base_name(provider->default_bin_path) : "main.rs");
    const char *source_text = is_lib ? (provider && provider->lib_template ? provider->lib_template : lib_template_source)
                                     : (provider && provider->bin_template ? provider->bin_template : manifest_template_source);
    if (write_scaffold_manifest(dir, name, language, kind, source_name,
                                source_text, 0, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(dir);
        return 1;
    }
    printf("Created %s package '%s' at %s\n",
           is_lib ? "library" : "binary", name, dir);
    free(dir);
    return 0;
}

static int cwd_basename(char *out, size_t out_size) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return 0;
    size_t length = strlen(cwd);
    while (length > 1 && cwd[length - 1] == '/') cwd[--length] = '\0';
    const char *name = base_name(cwd);
    if (!name[0] || !strcmp(name, "/")) return 0;
    if (strlen(name) + 1 > out_size) return 0;
    strcpy(out, name);
    return 1;
}

int cfpkg_cmd_init(int argc, char **argv) {
    ScaffoldOptions opts;
    if (parse_scaffold_options(argc, argv, &opts) != 0) return 2;
    if (opts.help) {
        fputs(init_help, stdout);
        return 0;
    }
    const char *path = opts.path ? opts.path : ".";
    char error[512];
    if (!cfpkg_path_exists(path)) {
        if (cfpkg_mkdir_p(path, error, sizeof(error)) != 0) {
            errorf("%s", error);
            return 1;
        }
    } else if (!cfpkg_is_directory(path)) {
        errorf("'%s' is not a directory", path);
        return 1;
    }
    size_t path_len = strlen(path);
    while (path_len > 1 && path[path_len - 1] == '/') path_len--;
    char *dir = dup_text(path, path_len);
    if (!dir) {
        errorf("out of memory");
        return 1;
    }
    char *manifest_path = package_manifest_path(dir);
    if (!manifest_path) {
        errorf("out of memory");
        free(dir);
        return 1;
    }
    if (cfpkg_path_exists(manifest_path)) {
        errorf("%s already exists in '%s'", base_name(manifest_path), dir);
        free(manifest_path);
        free(dir);
        return 1;
    }
    if (opts.workspace) {
        char *crates_dir = join_path(dir, "crates");
        int status = 0;
        if (!crates_dir ||
            cfpkg_mkdir_p(crates_dir, error, sizeof(error)) != 0 ||
            cfpkg_write_file(manifest_path, workspace_template_manifest,
                             strlen(workspace_template_manifest), error,
                             sizeof(error)) != 0) {
            errorf("%s", crates_dir ? error : "out of memory");
            status = 1;
        } else {
            printf("Initialized workspace at %s\n", dir);
        }
        free(crates_dir);
        free(manifest_path);
        free(dir);
        return status;
    }
    char name_buffer[256];
    const char *name = opts.name ? opts.name : base_name(dir);
    if (!opts.name &&
        (!strcmp(name, ".") || !strcmp(name, "..") || !name[0])) {
        if (!cwd_basename(name_buffer, sizeof(name_buffer))) {
            errorf("cannot determine package name for '%s'", path);
            free(manifest_path);
            free(dir);
            return 1;
        }
        name = name_buffer;
    }
    if (!cfpkg_valid_package_name(name)) {
        errorf("invalid package name '%s' for directory '%s'", name, dir);
        free(manifest_path);
        free(dir);
        return 1;
    }
    int is_lib = opts.lib;
    const char *language = opts.lang ? opts.lang : "rust";
    const CfPkgProvider *provider = cfpkg_provider_find(language);
    const char *kind = is_lib ? "lib" : "bin";
    const char *source_name = is_lib ? (provider && provider->default_lib_path ? base_name(provider->default_lib_path) : "lib.rs")
                                     : (provider && provider->default_bin_path ? base_name(provider->default_bin_path) : "main.rs");
    const char *source_text = is_lib ? (provider && provider->lib_template ? provider->lib_template : lib_template_source)
                                     : (provider && provider->bin_template ? provider->bin_template : manifest_template_source);
    if (write_scaffold_manifest(dir, name, language, kind, source_name,
                                source_text, 1, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(manifest_path);
        free(dir);
        return 1;
    }
    printf("Initialized %s package '%s' at %s\n",
           is_lib ? "library" : "binary", name, dir);
    free(manifest_path);
    free(dir);
    return 0;
}

/* ------------------------------------------------------------------ */
/* build / run shared                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *profile;
    int release;
    const char *target;
    const char *cfabric;
    const char *package;
    const char *bin;
    int lib_requested;
    int workspace;
    int watch;
    const char *root;
    const char *archive;
    const char *feature_args[32];
    size_t feature_arg_count;
    int no_default_features;
    int all_features;
    int assume_deps_checked;
    const char *unit;
    const char *stop_after;
    const char *diag_format;
    const char *filter_file;
    const char *filter_symbol;
    int max_errors;
    int recover_check;
    int no_cache;
    const char *trace_unit;
    const char *probe_unit;
    const char *probe_file;
    int trace_resolution;
    int jobs;
    char max_errors_arg[32];
    int test_list;
    int test_no_run;
    const char *test_pattern;
    int help;
    int arg_start;
} BuildOptions;

static int option_error(char *error, size_t error_size, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(error, error_size, fmt, args);
    va_end(args);
    return -1;
}

static int parse_build_options(int argc, char **argv, int run_mode,
                               int install_mode, BuildOptions *opts,
                               char *error, size_t error_size) {
    memset(opts, 0, sizeof(*opts));
    const char *assume_env = getenv("CFPKG_ASSUME_DEPS_CHECKED");
    if (assume_env && *assume_env && strcmp(assume_env, "0") != 0)
        opts->assume_deps_checked = 1;
    opts->target = "host";
    opts->arg_start = argc;
    int test_command = argc > 1 &&
        (!strcmp(argv[1], "test") || !strcmp(argv[1], "t"));
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (test_command && !strcmp(arg, "--list")) {
            opts->test_list = 1;
            continue;
        }
        if (test_command && !strcmp(arg, "--no-run")) {
            opts->test_no_run = 1;
            continue;
        }
        if (test_command && arg[0] != '-') {
            if (opts->test_pattern)
                return option_error(error, error_size,
                                    "at most one test filter pattern is supported");
            opts->test_pattern = arg;
            continue;
        }
        if (run_mode && !strcmp(arg, "--")) {
            opts->arg_start = i + 1;
            break;
        }
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            opts->help = 1;
            return 0;
        }
        if (!strcmp(arg, "-r") || !strcmp(arg, "--release")) {
            opts->release = 1;
            continue;
        }
        if (!strcmp(arg, "-p") || !strcmp(arg, "--package")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "%s requires a package name", arg);
            opts->package = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--package=", 10)) {
            if (!arg[10])
                return option_error(error, error_size,
                                    "--package requires a package name");
            opts->package = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--bin")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--bin requires a target name");
            opts->bin = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--bin=", 6)) {
            if (!arg[6])
                return option_error(error, error_size,
                                    "--bin requires a target name");
            opts->bin = arg + 6;
            continue;
        }
        if (!strcmp(arg, "--lib")) {
            opts->lib_requested = 1;
            continue;
        }
        if (!strcmp(arg, "--watch") &&
            (!strcmp(argv[1], "build") || !strcmp(argv[1], "b"))) {
            opts->watch = 1;
            continue;
        }
        if (!strcmp(arg, "--workspace")) {
            opts->workspace = 1;
            continue;
        }
        if (install_mode && !strcmp(arg, "--root")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--root requires a directory");
            opts->root = argv[++i];
            continue;
        }
        if (install_mode && !strncmp(arg, "--root=", 7)) {
            if (!arg[7])
                return option_error(error, error_size,
                                    "--root requires a directory");
            opts->root = arg + 7;
            continue;
        }
        if (install_mode && !strcmp(arg, "--archive")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--archive requires a path");
            opts->archive = argv[++i];
            continue;
        }
        if (install_mode && !strncmp(arg, "--archive=", 10)) {
            if (!arg[10])
                return option_error(error, error_size,
                                    "--archive requires a path");
            opts->archive = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--no-default-features") || !strcmp(arg, "-n")) {
            opts->no_default_features = 1;
            continue;
        }
        if (!strcmp(arg, "--all-features")) {
            opts->all_features = 1;
            continue;
        }
        if (!strcmp(arg, "--assume-deps-checked")) {
            opts->assume_deps_checked = 1;
            continue;
        }
        if (!strcmp(arg, "--no-cache")) {
            opts->no_cache = 1;
            setenv("CFPKG_NO_CACHE", "1", 1);
            continue;
        }
        if (!strcmp(arg, "--recover-check")) {
            opts->recover_check = 1;
            continue;
        }
        if (!strcmp(arg, "--trace-resolution")) {
            opts->trace_resolution = 1;
            continue;
        }
        if (!strcmp(arg, "-j") || !strcmp(arg, "--jobs")) {
            int auto_jobs = 1;
            const char *value = NULL;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                value = argv[++i];
                auto_jobs = 0;
            }
            if (auto_jobs) {
                opts->jobs = -1;
                continue;
            }
            char *end = NULL;
            long n = strtol(value, &end, 10);
            if (!end || *end || n < 1 || n > 1024)
                return option_error(error, error_size,
                                    "%s requires 1 to 1024 jobs", arg);
            opts->jobs = (int)n;
            continue;
        }
        if (!strncmp(arg, "-j", 2) && arg[2]) {
            char *end = NULL;
            long n = strtol(arg + 2, &end, 10);
            if (!end || *end || n < 1 || n > 1024)
                return option_error(error, error_size,
                                    "-j requires 1 to 1024 jobs");
            opts->jobs = (int)n;
            continue;
        }
        if (!strncmp(arg, "--jobs=", 7)) {
            const char *value = arg + 7;
            char *end = NULL;
            long n = strtol(value, &end, 10);
            if (!*value || !end || *end || n < 1 || n > 1024)
                return option_error(error, error_size,
                                    "--jobs requires 1 to 1024 jobs");
            opts->jobs = (int)n;
            continue;
        }
        if (!strcmp(arg, "--unit") || !strcmp(arg, "--file") ||
            !strcmp(arg, "--symbol") || !strcmp(arg, "--stop-after") ||
            !strcmp(arg, "--diag-format") || !strcmp(arg, "--max-errors") ||
            !strcmp(arg, "--trace-unit") || !strcmp(arg, "--probe-unit") ||
            !strcmp(arg, "--probe-file")) {
            const char *value = i + 1 < argc ? argv[i + 1] : NULL;
            if (!value || !*value) {
                return option_error(error, error_size, "%s requires a value", arg);
            }
            i++;
            if (!strcmp(arg, "--unit")) {
                opts->unit = value;
            } else if (!strcmp(arg, "--file")) {
                opts->filter_file = value;
            } else if (!strcmp(arg, "--symbol")) {
                opts->filter_symbol = value;
            } else if (!strcmp(arg, "--stop-after")) {
                opts->stop_after = value;
            } else if (!strcmp(arg, "--diag-format")) {
                opts->diag_format = value;
            } else if (!strcmp(arg, "--trace-unit")) {
                opts->trace_unit = value;
            } else if (!strcmp(arg, "--probe-unit")) {
                opts->probe_unit = value;
            } else if (!strcmp(arg, "--probe-file")) {
                opts->probe_file = value;
            } else {
                char *end = NULL;
                long n = strtol(value, &end, 10);
                if (!end || *end || n <= 0 || n > 100000)
                    return option_error(error, error_size,
                                        "--max-errors requires a positive integer");
                opts->max_errors = (int)n;
            }
            continue;
        }
        if (!strncmp(arg, "--unit=", 7)) {
            opts->unit = arg + 7;
            continue;
        }
        if (!strncmp(arg, "--file=", 7)) {
            opts->filter_file = arg + 7;
            continue;
        }
        if (!strncmp(arg, "--symbol=", 9)) {
            opts->filter_symbol = arg + 9;
            continue;
        }
        if (!strncmp(arg, "--stop-after=", 13)) {
            opts->stop_after = arg + 13;
            continue;
        }
        if (!strncmp(arg, "--diag-format=", 14)) {
            opts->diag_format = arg + 14;
            continue;
        }
        if (!strncmp(arg, "--max-errors=", 13)) {
            const char *value = arg + 13;
            char *end = NULL;
            long n = strtol(value, &end, 10);
            if (!*value || !end || *end || n <= 0 || n > 100000)
                return option_error(error, error_size,
                                    "--max-errors requires a positive integer");
            opts->max_errors = (int)n;
            continue;
        }
        if (!strncmp(arg, "--trace-unit=", 13)) { opts->trace_unit = arg + 13; continue; }
        if (!strncmp(arg, "--probe-unit=", 13)) { opts->probe_unit = arg + 13; continue; }
        if (!strncmp(arg, "--probe-file=", 13)) { opts->probe_file = arg + 13; continue; }
        if (!strncmp(arg, "--features=", 11)) {
            if (!arg[11])
                return option_error(error, error_size,
                                    "--features requires a value");
            if (opts->feature_arg_count >= 32)
                return option_error(error, error_size,
                                    "too many --features arguments");
            opts->feature_args[opts->feature_arg_count++] = arg + 11;
            continue;
        }
        if (!strcmp(arg, "--features") || !strcmp(arg, "-f") || !strcmp(arg, "-nf")) {
            if (!strcmp(arg, "-nf")) opts->no_default_features = 1;
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--features requires a value");
            if (opts->feature_arg_count >= 32)
                return option_error(error, error_size,
                                    "too many --features arguments");
            opts->feature_args[opts->feature_arg_count++] = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--profile=", 10)) {
            if (!arg[10])
                return option_error(error, error_size,
                                    "--profile requires a value");
            opts->profile = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--profile")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--profile requires a value");
            opts->profile = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--target=", 9)) {
            if (!arg[9])
                return option_error(error, error_size,
                                    "--target requires a value");
            opts->target = arg + 9;
            continue;
        }
        if (!strcmp(arg, "--target")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--target requires a value");
            opts->target = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--cfabric=", 10)) {
            if (!arg[10])
                return option_error(error, error_size,
                                    "--cfabric requires a value");
            opts->cfabric = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--cfabric")) {
            if (i + 1 >= argc)
                return option_error(error, error_size,
                                    "--cfabric requires a value");
            opts->cfabric = argv[++i];
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0')
            return option_error(error, error_size, "unknown option '%s'", arg);
        if (run_mode)
            return option_error(error, error_size,
                                "unexpected argument '%s' (use '--' to pass arguments to the program)",
                                arg);
        return option_error(error, error_size, "unexpected argument '%s'",
                            arg);
    }
    if (opts->release && opts->profile)
        return option_error(error, error_size,
                            "--release cannot be combined with --profile");
    if (opts->bin && opts->lib_requested)
        return option_error(error, error_size,
                            "--bin cannot be combined with --lib");
    return 0;
}

static char *path_normalize(const char *path);

typedef struct {
    CfPkgPackageNode *nodes;
    size_t node_count;
    size_t node_cap;
    unsigned char *states;
    CfPkgManifest **owned;
    size_t owned_count;
    size_t owned_cap;
    int owns_node_strings;
    char **proc_macro_names;
    size_t proc_macro_count;
    size_t proc_macro_cap;
} GraphStorage;

static int g_suppress_lockfile = 0;

typedef struct {
    char *root;
    char *target_base;
    char *workspace_root;
    CfPkgManifest *manifest;
    GraphStorage graph_storage;
    CfPkgPackageGraph graph;
    /* Valid only for this load, until a build script may change inputs. */
    char root_checksum[65];
} LoadedPackage;

static void graph_storage_free(GraphStorage *gs) {
    for (size_t i = 0; i < gs->node_count; i++) {
        free((char *)gs->nodes[i].crate_name);
        free((char *)gs->nodes[i].root);
        free((char *)gs->nodes[i].source_path);
        free((char *)gs->nodes[i].source_kind);
        free((char *)gs->nodes[i].source_git);
        free((char *)gs->nodes[i].source_rev);
        if (gs->owns_node_strings) {
            for (size_t d = 0; gs->nodes[i].dep_names &&
                               d < gs->nodes[i].dep_count; d++)
                free((void *)gs->nodes[i].dep_names[d]);
            for (size_t d = 0; gs->nodes[i].dep_package_names &&
                               d < gs->nodes[i].dep_count; d++)
                free((void *)gs->nodes[i].dep_package_names[d]);
            if (gs->nodes[i].features)
                for (size_t f = 0; f < gs->nodes[i].feature_count; f++)
                    free((void *)gs->nodes[i].features[f]);
        }
        free((void *)gs->nodes[i].dep_names);
        free((void *)gs->nodes[i].dep_package_names);
        free((void *)gs->nodes[i].features);
    }
    free(gs->nodes);
    free(gs->states);
    for (size_t i = 0; i < gs->proc_macro_count; i++)
        free(gs->proc_macro_names[i]);
    free(gs->proc_macro_names);
    for (size_t i = 0; i < gs->owned_count; i++)
        cfpkg_manifest_free(gs->owned[i]);
    free(gs->owned);
    memset(gs, 0, sizeof(*gs));
}

static char *normalize_abs_path(const char *raw) {
    char cwd[4096];
    char *full = NULL;
    if (raw[0] == '/') {
        full = dup_text(raw, strlen(raw));
    } else {
        if (!getcwd(cwd, sizeof(cwd))) return NULL;
        char *joined = join_path(cwd, raw);
        if (!joined) return NULL;
        full = path_normalize(joined);
        free(joined);
        return full;
    }
    if (!full) return NULL;
    char *normalized = path_normalize(full);
    free(full);
    return normalized;
}

static char *path_normalize(const char *path) {
    size_t len = strlen(path);
    char *copy = dup_text(path, len);
    if (!copy) return NULL;
    char **parts = (char **)malloc((len / 2 + 3) * sizeof(char *));
    if (!parts) {
        free(copy);
        return NULL;
    }
    size_t count = 0;
    char *cursor = copy;
    while (*cursor) {
        while (*cursor == '/') cursor++;
        if (!*cursor) break;
        char *start = cursor;
        while (*cursor && *cursor != '/') cursor++;
        if (*cursor) *cursor++ = '\0';
        if (!strcmp(start, ".")) continue;
        if (!strcmp(start, "..")) {
            if (count) count--;
            continue;
        }
        parts[count++] = start;
    }
    size_t out_len = 1;
    for (size_t i = 0; i < count; i++) out_len += strlen(parts[i]) + 1;
    char *result = (char *)malloc(out_len + 1);
    if (!result) {
        free(parts);
        free(copy);
        return NULL;
    }
    char *out = result;
    *out++ = '/';
    for (size_t i = 0; i < count; i++) {
        size_t plen = strlen(parts[i]);
        memcpy(out, parts[i], plen);
        out += plen;
        if (i + 1 < count) *out++ = '/';
    }
    *out = '\0';
    free(parts);
    free(copy);
    return result;
}

static char *resolve_relative_path(const char *base, const char *path) {
    if (path[0] == '/') return normalize_abs_path(path);
    char *joined = join_path(base, path);
    if (!joined) return NULL;
    char *normalized = normalize_abs_path(joined);
    free(joined);
    return normalized;
}

static char *crate_ident_dup(const char *package_name) {
    char *ident = dup_text(package_name, strlen(package_name));
    if (!ident) return NULL;
    for (char *p = ident; *p; p++)
        if (*p == '-') *p = '_';
    return ident;
}

#define CFPKG_ACT_FEATURES 256
#define CFPKG_ACT_DEPENDENCIES 128
#define CFPKG_ACT_DEP_SPECS 128

typedef struct {
    const char *features[CFPKG_ACT_FEATURES];
    size_t feature_count;
    const char *active_optional[CFPKG_ACT_DEPENDENCIES];
    size_t active_optional_count;
    const char *dep_feature_specs[CFPKG_ACT_DEP_SPECS];
    size_t dep_feature_spec_count;
} PackageActivation;

typedef struct {
    const CfPkgManifest *manifest;
    PackageActivation *out;
    unsigned char feature_enabled[CFPKG_ACT_FEATURES];
    unsigned char optional_active[CFPKG_ACT_DEPENDENCIES];
    unsigned char implicit_feature[CFPKG_ACT_DEPENDENCIES];
    int queue[CFPKG_ACT_FEATURES];
    size_t qhead;
    size_t qtail;
    char *error;
    size_t error_size;
    int failed;
} ActivationState;

typedef struct {
    const char *const *requested;
    size_t requested_count;
    int include_default;
    int include_all;
} NodeFeatureRequest;

static int find_manifest_dep_index(const CfPkgManifest *manifest,
                                   const char *name, size_t length) {
    for (size_t i = 0; i < manifest->dependency_count; i++) {
        if (strlen(manifest->dependencies[i].name) == length &&
            !memcmp(manifest->dependencies[i].name, name, length))
            return (int)i;
    }
    return -1;
}

static int find_manifest_feature_index(const CfPkgManifest *manifest,
                                       const char *name, size_t length) {
    for (size_t i = 0; i < manifest->feature_count; i++) {
        if (strlen(manifest->features[i].name) == length &&
            !memcmp(manifest->features[i].name, name, length))
            return (int)i;
    }
    return -1;
}

static int activation_optional_is_active(const PackageActivation *activation,
                                         const char *name) {
    for (size_t i = 0; i < activation->active_optional_count; i++) {
        if (!strcmp(activation->active_optional[i], name)) return 1;
    }
    return 0;
}

static void act_fail(ActivationState *st, const char *fmt, ...) {
    if (st->failed) return;
    st->failed = 1;
    va_list args;
    va_start(args, fmt);
    vsnprintf(st->error, st->error_size, fmt, args);
    va_end(args);
}

static void act_enqueue(ActivationState *st, int index) {
    if (index < 0 || (size_t)index >= st->manifest->feature_count) return;
    if (st->feature_enabled[index]) return;
    st->feature_enabled[index] = 1;
    st->queue[st->qtail++] = index;
}

static void act_enable_optional(ActivationState *st, int dep_index,
                                int implicit_feature) {
    if (dep_index < 0 ||
        (size_t)dep_index >= st->manifest->dependency_count)
        return;
    st->optional_active[dep_index] = 1;
    if (implicit_feature) st->implicit_feature[dep_index] = 1;
}

static void act_seed_name(ActivationState *st, const char *name, size_t length) {
    if (st->failed) return;
    int idx = find_manifest_feature_index(st->manifest, name, length);
    if (idx >= 0) {
        act_enqueue(st, idx);
        return;
    }
    int dep_idx = find_manifest_dep_index(st->manifest, name, length);
    if (dep_idx >= 0 && st->manifest->dependencies[dep_idx].optional) {
        act_enable_optional(st, dep_idx, 1);
        return;
    }
    act_fail(st, "unknown feature '%.*s'", (int)length, name);
}

static void act_handle_member(ActivationState *st, const char *member) {
    if (st->failed) return;
    size_t mlen = strlen(member);
    if (mlen >= 4 && !memcmp(member, "dep:", 4)) {
        const char *dep_name = member + 4;
        int dep_idx = find_manifest_dep_index(st->manifest, dep_name,
                                              strlen(dep_name));
        if (dep_idx < 0 || !st->manifest->dependencies[dep_idx].optional) {
            if (st->manifest->lax_features) return;
            act_fail(st, "feature references unknown optional dependency '%s'",
                     dep_name);
            return;
        }
        act_enable_optional(st, dep_idx, 0);
        return;
    }
    const char *slash = strchr(member, '/');
    if (slash) {
        int weak = slash > member && slash[-1] == '?';
        size_t dep_len = (size_t)(slash - member) - (weak ? (size_t)1 : 0);
        if (!dep_len) {
            act_fail(st, "feature has invalid dependency feature '%s'", member);
            return;
        }
        int dep_idx = find_manifest_dep_index(st->manifest, member, dep_len);
        if (dep_idx < 0) {
            if (st->manifest->lax_features) return;
            act_fail(st, "feature references unknown dependency '%.*s'",
                     (int)dep_len, member);
            return;
        }
        if (!weak && st->manifest->dependencies[dep_idx].optional)
            act_enable_optional(st, dep_idx, 0);
        int seen = 0;
        for (size_t i = 0; i < st->out->dep_feature_spec_count; i++) {
            if (!strcmp(st->out->dep_feature_specs[i], member)) {
                seen = 1;
                break;
            }
        }
        if (!seen) {
            if (st->out->dep_feature_spec_count >= CFPKG_ACT_DEP_SPECS) {
                act_fail(st, "too many dependency feature requests");
                return;
            }
            st->out->dep_feature_specs[st->out->dep_feature_spec_count++] =
                member;
        }
        return;
    }
    int idx = find_manifest_feature_index(st->manifest, member, mlen);
    if (idx >= 0) {
        act_enqueue(st, idx);
        return;
    }
    int dep_idx = find_manifest_dep_index(st->manifest, member, mlen);
    if (dep_idx >= 0 && st->manifest->dependencies[dep_idx].optional) {
        act_enable_optional(st, dep_idx, 1);
        return;
    }
    if (!strcmp(member, "default")) return;
    if (st->manifest->lax_features) return;
    act_fail(st, "unknown feature '%s'", member);
}

static int add_activation_feature(PackageActivation *out, const char *name) {
    for (size_t i = 0; i < out->feature_count; i++) {
        if (!strcmp(out->features[i], name)) return 0;
    }
    if (out->feature_count >= CFPKG_ACT_FEATURES) return -1;
    out->features[out->feature_count++] = name;
    return 0;
}

static int expand_package_activation(const CfPkgManifest *manifest,
                                      const char *const *seeds,
                                      size_t seed_count,
                                      int include_default,
                                      int include_all,
                                      PackageActivation *out, char *error,
                                      size_t error_size) {
    memset(out, 0, sizeof(*out));
    if (manifest->feature_count > CFPKG_ACT_FEATURES) {
        snprintf(error, error_size, "too many features (max %d)",
                 CFPKG_ACT_FEATURES);
        return -1;
    }
    if (manifest->dependency_count > CFPKG_ACT_DEPENDENCIES) {
        snprintf(error, error_size, "too many dependencies (max %d)",
                 CFPKG_ACT_DEPENDENCIES);
        return -1;
    }
    ActivationState st;
    memset(&st, 0, sizeof(st));
    st.manifest = manifest;
    st.out = out;
    st.error = error;
    st.error_size = error_size;
    if (include_all) {
        for (size_t i = 0; i < manifest->feature_count; i++)
            act_enqueue(&st, (int)i);
        for (size_t i = 0; i < manifest->dependency_count; i++) {
            if (manifest->dependencies[i].optional)
                act_enable_optional(&st, (int)i, 1);
        }
    } else {
        if (include_default) {
            int def = find_manifest_feature_index(manifest, "default", 7);
            if (def >= 0) act_enqueue(&st, def);
        }
        for (size_t i = 0; i < seed_count && !st.failed; i++)
            act_seed_name(&st, seeds[i], strlen(seeds[i]));
    }
    while (!st.failed && st.qhead < st.qtail) {
        int idx = st.queue[st.qhead++];
        const CfPkgFeature *feature = &manifest->features[idx];
        for (size_t j = 0; j < feature->member_count && !st.failed; j++)
            act_handle_member(&st, feature->members[j]);
        for (size_t j = 0; j < feature->require_count && !st.failed; j++)
            act_handle_member(&st, feature->requires[j]);
    }
    if (st.failed) return -1;
    out->feature_count = 0;
    for (size_t i = 0; i < manifest->feature_count; i++) {
        if (!st.feature_enabled[i]) continue;
        if (add_activation_feature(out, manifest->features[i].name) != 0) {
            snprintf(error, error_size, "too many active features");
            return -1;
        }
    }
    for (size_t i = 0; i < manifest->dependency_count; i++) {
        if (!manifest->dependencies[i].optional || !st.optional_active[i] ||
            !st.implicit_feature[i])
            continue;
        const char *name = manifest->dependencies[i].name;
        int explicit = find_manifest_feature_index(manifest, name,
                                                   strlen(name)) >= 0;
        if (!explicit && add_activation_feature(out, name) != 0) {
            snprintf(error, error_size, "too many active features");
            return -1;
        }
    }
    out->active_optional_count = 0;
    for (size_t i = 0; i < manifest->dependency_count; i++) {
        if (!manifest->dependencies[i].optional || !st.optional_active[i])
            continue;
        out->active_optional[out->active_optional_count++] =
            manifest->dependencies[i].name;
    }
    return 0;
}

static int resolve_package_activation(const CfPkgManifest *manifest,
                                      const char *const *seeds, size_t seed_count,
                                      int include_default, int include_all,
                                      PackageActivation *out, char *error, size_t error_size) {
    if (expand_package_activation(manifest, seeds, seed_count, include_default, include_all,
                                  out, error, error_size)) return -1;
    for (size_t i = 0; i < out->feature_count; i++) {
        const CfPkgFeature *f = cfpkg_manifest_find_feature(manifest, out->features[i]);
        if (!f) continue;
        for (size_t j = 0; j < f->conflict_count; j++) {
            for (size_t k = 0; k < out->feature_count; k++) {
                if (strcmp(f->conflicts[j], out->features[k])) continue;
                snprintf(error, error_size, "feature '%s' conflicts with '%s'",
                         f->name, f->conflicts[j]);
                return -1;
            }
        }
    }
    return 0;
}

static int graph_add_proc_macro(GraphStorage *gs, const char *name,
                                const char *lib_name) {
    char *ident = crate_ident_dup(lib_name ? lib_name : name);
    if (!ident) return -1;
    for (size_t i = 0; i < gs->proc_macro_count; i++) {
        if (!strcmp(gs->proc_macro_names[i], ident)) {
            free(ident);
            return 0;
        }
    }
    if (gs->proc_macro_count == gs->proc_macro_cap) {
        size_t cap = gs->proc_macro_cap ? gs->proc_macro_cap * 2 : 8;
        char **grown = (char **)realloc(gs->proc_macro_names,
                                        cap * sizeof(*grown));
        if (!grown) {
            free(ident);
            return -1;
        }
        gs->proc_macro_names = grown;
        gs->proc_macro_cap = cap;
    }
    gs->proc_macro_names[gs->proc_macro_count++] = ident;
    return 0;
}

static int graph_add_node(LoadedPackage *pkg, const char *root_abs,
                          CfPkgManifest *manifest, int is_root, int is_lib,
                          int include_dev, const char *root_bin_name,
                          const char *root_bin_path,
                          const char *source_kind, const char *source_git,
                          const char *source_rev,
                          const char *forced_crate_name,
                          const PackageActivation *forced_activation,
                          int include_all_optional,
                          NodeFeatureRequest feature_request,
                          int *out_index) {
    GraphStorage *gs = &pkg->graph_storage;
    PackageActivation local_activation;
    const PackageActivation *active = forced_activation;
    CfPkgPackageNode *node = NULL;
    int index = -1;
    const char *name_source = forced_crate_name
                                  ? forced_crate_name
                                  : (is_lib ? manifest->lib_name
                                            : (is_root && root_bin_name
                                                   ? root_bin_name
                                                   : manifest->name));
    if (!name_source) name_source = manifest->name;
    char *crate_name = crate_ident_dup(name_source);
    if (!crate_name) {
        errorf("out of memory");
        return 1;
    }
    if (!is_lib && is_root && manifest->has_lib && manifest->lib_name) {
        char *lib_ident = crate_ident_dup(manifest->lib_name);
        if (!lib_ident) {
            free(crate_name);
            errorf("out of memory");
            return 1;
        }
        if (!strcmp(crate_name, lib_ident)) {
            size_t length = strlen(crate_name);
            char *grown = (char *)realloc(crate_name, length + 5);
            if (!grown) {
                free(crate_name);
                free(lib_ident);
                errorf("out of memory");
                return 1;
            }
            crate_name = grown;
            memcpy(crate_name + length, "_bin", 5);
        }
        free(lib_ident);
    }
    int include_all = 0;
    /* Give a second package or version a distinct graph identity while keeping the
     * source spelling for imports from its direct dependents. */
    size_t import_len = 0;
    for (size_t i = 0; is_lib && !is_root && i < gs->node_count; i++) {
        const CfPkgPackageNode *other = &gs->nodes[i];
        if (strcmp(other->crate_name, crate_name) || !other->is_lib ||
            !manifest->version || !other->version ||
            (!strcmp(other->package_name, manifest->name) &&
             !strcmp(other->version, manifest->version)) ||
            strcmp(manifest->language, "rust")) continue;
        import_len = strlen(crate_name);
        char id[64];
        int n = !strcmp(other->package_name, manifest->name)
                    ? snprintf(id, sizeof(id), "%s__v%s", crate_name, manifest->version)
                    : snprintf(id, sizeof(id), "%s__%s_v%s", crate_name,
                               manifest->name, manifest->version);
        if (n < 0 || (size_t)n >= sizeof(id)) {
            errorf("versioned crate name too long for '%s'", crate_name);
            free(crate_name);
            return 1;
        }
        for (char *c = id + import_len; *c; c++)
            if (*c == '.' || *c == '-' || *c == '+') *c = '_';
        free(crate_name);
        crate_name = dup_text(id, (size_t)n);
        if (!crate_name) {
            errorf("out of memory");
            return 1;
        }
        break;
    }
    int existing = -1;
    for (size_t i = 0; i < gs->node_count; i++) {
        if (!strcmp(gs->nodes[i].root, root_abs) &&
            gs->nodes[i].is_lib == is_lib &&
            !strcmp(gs->nodes[i].crate_name, crate_name)) {
            existing = (int)i;
            break;
        }
    }
    if (existing >= 0) {
        free(crate_name);
        if (!is_root && gs->states[existing] == 1) {
            errorf("dependency cycle detected involving '%s'",
                   gs->nodes[existing].crate_name);
            return 1;
        }
        CfPkgPackageNode *existing_node = &gs->nodes[existing];
        if (forced_activation) {
            *out_index = existing;
            return 0;
        }
        /* Cargo unifies features across all edges. Merge this edge's
         * requested features with the features already active on the node;
         * if any new feature appeared, rebuild the node's dependency edges. */
        size_t old_count = existing_node->feature_count;
        size_t extra_count = feature_request.requested_count;
        const char **seeds = NULL;
        size_t seed_count = 0;
        if (old_count + extra_count) {
            seeds = (const char **)calloc(old_count + extra_count,
                                          sizeof(*seeds));
            if (!seeds) {
                errorf("out of memory");
                return 1;
            }
            for (size_t i = 0; i < old_count; i++) {
                int dup = 0;
                for (size_t k = 0; k < seed_count; k++)
                    if (!strcmp(seeds[k], existing_node->features[i])) {
                        dup = 1;
                        break;
                    }
                if (!dup) seeds[seed_count++] = existing_node->features[i];
            }
            for (size_t i = 0; i < extra_count; i++) {
                const char *name = feature_request.requested[i];
                int dup = 0;
                for (size_t k = 0; k < seed_count; k++)
                    if (!strcmp(seeds[k], name)) {
                        dup = 1;
                        break;
                    }
                if (!dup) seeds[seed_count++] = name;
            }
        }
        PackageActivation merged;
        char activation_error[256];
        if (resolve_package_activation(
                existing_node->manifest, seeds, seed_count,
                feature_request.include_default, 0, &merged,
                activation_error, sizeof(activation_error)) != 0) {
            errorf("package '%s': %s", existing_node->manifest->name,
                   activation_error);
            free(seeds);
            return 1;
        }
        free(seeds);
        int same = merged.feature_count == old_count;
        for (size_t i = 0; same && i < old_count; i++)
            if (strcmp(merged.features[i], existing_node->features[i]) != 0)
                same = 0;
        if (same) {
            *out_index = existing;
            return 0;
        }
        free((void *)existing_node->features);
        existing_node->features = NULL;
        existing_node->feature_count = 0;
        if (merged.feature_count) {
            existing_node->features = (const char **)malloc(
                merged.feature_count * sizeof(*existing_node->features));
            if (!existing_node->features) {
                errorf("out of memory");
                return 1;
            }
            for (size_t i = 0; i < merged.feature_count; i++)
                existing_node->features[i] = merged.features[i];
            existing_node->feature_count = merged.feature_count;
        }
        free((void *)existing_node->dep_names);
        free((void *)existing_node->dep_package_names);
        existing_node->dep_names = NULL;
        existing_node->dep_package_names = NULL;
        existing_node->dep_count = 0;
        local_activation = merged;
        active = &local_activation;
        gs->states[existing] = 1;
        node = &gs->nodes[existing];
        index = existing;
    } else {
    if (!is_root) {
        for (size_t i = 0; i < gs->node_count; i++) {
            if (!strcmp(gs->nodes[i].root, root_abs) &&
                gs->nodes[i].is_lib && gs->states[i] == 1) {
                errorf("dependency cycle detected involving '%s'",
                       gs->nodes[i].crate_name);
                free(crate_name);
                return 1;
            }
        }
    }
    for (size_t i = 0; i < gs->node_count; i++) {
        if (!strcmp(gs->nodes[i].crate_name, crate_name)) {
            errorf("two packages provide crate name '%s' (%s and %s)",
                   crate_name, gs->nodes[i].root, root_abs);
            free(crate_name);
            return 1;
        }
    }
    /* The all-optional mode is used to build a lock graph for as many feature
     * combinations as possible.  Like Cargo, it activates every feature of
     * the package being locked, but transitive crates only receive the
     * features requested by their dependents.  Forcing all optional deps of
     * every transitive crate on would also pull in CLI-only dependencies and
     * manufacture cycles that can never be enabled together. */
    include_all = include_all_optional && is_root;
    if (!active) {
        NodeFeatureRequest effective_request = feature_request;
        if (include_all) {
            effective_request.requested = NULL;
            effective_request.requested_count = 0;
            effective_request.include_default = 1;
            effective_request.include_all = 1;
        }
        char activation_error[256];
        /* Discovery visits mutually exclusive features together. */
        if ((include_all_optional ? expand_package_activation : resolve_package_activation)(
                manifest, effective_request.requested,
                effective_request.requested_count,
                effective_request.include_default,
                effective_request.include_all, &local_activation,
                activation_error, sizeof(activation_error)) != 0) {
            errorf("package '%s': %s", manifest->name, activation_error);
            free(crate_name);
            return 1;
        }
        active = &local_activation;
    }
    const char *source_rel;
    if (is_lib)
        source_rel = manifest->lib_path;
    else if (is_root && root_bin_path)
        source_rel = root_bin_path;
    else
        source_rel = manifest->bin_path;
    char *source_abs = source_rel ? resolve_relative_path(root_abs, source_rel)
                                  : NULL;
    char *root_copy = dup_text(root_abs, strlen(root_abs));
    if (!source_abs || !root_copy) {
        errorf("out of memory");
        free(crate_name);
        free(source_abs);
        free(root_copy);
        return 1;
    }
    if (gs->node_count == gs->node_cap) {
        size_t cap = gs->node_cap ? gs->node_cap * 2 : 8;
        CfPkgPackageNode *nodes = (CfPkgPackageNode *)realloc(
            gs->nodes, cap * sizeof(*nodes));
        if (!nodes) {
            errorf("out of memory");
            free(crate_name);
            free(source_abs);
            free(root_copy);
            return 1;
        }
        gs->nodes = nodes;
        unsigned char *states = (unsigned char *)realloc(gs->states, cap);
        if (!states) {
            errorf("out of memory");
            free(crate_name);
            free(source_abs);
            free(root_copy);
            return 1;
        }
        gs->states = states;
        gs->node_cap = cap;
    }
    index = (int)gs->node_count++;
    node = &gs->nodes[index];
    memset(node, 0, sizeof(*node));
    node->import_len = import_len;
    node->crate_name = crate_name;
    node->package_name = manifest->name;
    node->version = manifest->version;
    node->language = manifest->language;
    node->root = root_copy;
    node->source_path = source_abs;
    node->source_kind = dup_text(source_kind ? source_kind : "path",
                                 strlen(source_kind ? source_kind : "path"));
    node->source_git = source_git ? dup_text(source_git, strlen(source_git)) : NULL;
    node->source_rev = source_rev ? dup_text(source_rev, strlen(source_rev)) : NULL;
    node->manifest = manifest;
    node->is_lib = is_lib;
    if (active->feature_count) {
        node->features = (const char **)malloc(active->feature_count *
                                                sizeof(*node->features));
        if (!node->features) {
            errorf("out of memory");
            return 1;
        }
        for (size_t i = 0; i < active->feature_count; i++)
            node->features[i] = active->features[i];
        node->feature_count = active->feature_count;
    }
    }
    gs->states[index] = 1; /* visiting */

    size_t regular_deps = manifest->dependency_count;
    size_t upper_deps = regular_deps;
    if (is_root && include_dev) upper_deps += manifest->dev_dependency_count;
    int self_lib = (!is_lib && is_root && manifest->has_lib) ? 1 : 0;
    size_t capacity = upper_deps + (size_t)self_lib;
    const char **dep_names = capacity
                                 ? (const char **)calloc(capacity,
                                                         sizeof(*dep_names))
                                 : NULL;
    const char **dep_packages =
        capacity ? (const char **)calloc(capacity, sizeof(*dep_packages))
                 : NULL;
    if (capacity && (!dep_names || !dep_packages)) {
        errorf("out of memory");
        free(dep_names);
        free(dep_packages);
        return 1;
    }
    size_t actual_deps = 0;
    for (size_t i = 0; i < upper_deps; i++) {
        const CfPkgDependency *dep = i < regular_deps
                                         ? &manifest->dependencies[i]
                                         : &manifest->dev_dependencies[i - regular_deps];
        if (dep->optional && !include_all &&
            !activation_optional_is_active(active, dep->name))
            continue;
        char *resolve_base = normalize_abs_path(pkg->workspace_root
                                                    ? pkg->workspace_root
                                                    : pkg->root);
        if (!resolve_base) {
            errorf("out of memory");
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        char *dep_root = NULL;
        char *dep_source_kind = NULL;
        char *dep_git_url = NULL;
        char *dep_git_rev = NULL;
        char error[512];
        error[0] = '\0';
        if (cfpkg_resolve_dependency(resolve_base, root_abs, dep, &dep_root,
                                     &dep_source_kind, &dep_git_url,
                                     &dep_git_rev, error, sizeof(error)) != 0) {
            errorf("dependency '%s': %s", dep->name, error);
            free(resolve_base);
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        free(resolve_base);
        if (!strcmp(dep_root, root_abs)) {
            /* Cargo allows a package to list itself as a dev-dependency to
             * enable features during tests; it is not a graph dependency. */
            free(dep_root);
            free(dep_source_kind);
            free(dep_git_url);
            free(dep_git_rev);
            continue;
        }
        CfPkgManifest *dep_manifest = NULL;
        if (cfpkg_load_crate_manifest(dep_root, &dep_manifest, error,
                                      sizeof(error)) != 0) {
            errorf("dependency '%s': %s", dep->name, error);
            free(dep_root);
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        if (dep->version && dep_manifest->version &&
            !cfpkg_version_matches_req(dep_manifest->version, dep->version)) {
            errorf("dependency '%s' version '%s' does not satisfy requirement '%s'",
                   dep->name, dep_manifest->version, dep->version);
            cfpkg_manifest_free(dep_manifest);
            free(dep_root);
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        if (dep->package) {
            if (strcmp(dep_manifest->name, dep->package) != 0) {
                errorf("dependency '%s': package '%s' does not match manifest package '%s'",
                       dep->name, dep->package, dep_manifest->name);
                cfpkg_manifest_free(dep_manifest);
                free(dep_root);
                free(dep_names);
                free(dep_packages);
                return 1;
            }
        } else {
            char *key_ident = crate_ident_dup(dep->name);
            char *pkg_ident = crate_ident_dup(dep_manifest->name);
            if (!key_ident || !pkg_ident) {
                errorf("out of memory");
                free(key_ident);
                free(pkg_ident);
                cfpkg_manifest_free(dep_manifest);
                free(dep_root);
                free(dep_names);
                free(dep_packages);
                return 1;
            }
            if (strcmp(key_ident, pkg_ident) != 0) {
                errorf("dependency '%s' points to package '%s' (use package = \"%s\" to rename)",
                       dep->name, dep_manifest->name, dep_manifest->name);
                free(key_ident);
                free(pkg_ident);
                cfpkg_manifest_free(dep_manifest);
                free(dep_root);
                free(dep_names);
                free(dep_packages);
                return 1;
            }
            free(key_ident);
            free(pkg_ident);
        }
        if (!dep_manifest->has_lib) {
            errorf("dependency '%s' must be a library package (kind = \"lib\" or [lib])",
                   dep->name);
            cfpkg_manifest_free(dep_manifest);
            free(dep_root);
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        /* Native C packages pass library sources to the selected compiler. */
        int native_edge = !strcmp(manifest->language, "c") && !dep_manifest->is_proc_macro;
        native_edge |= (!strcmp(manifest->language, "ts") || !strcmp(manifest->language, "python")) &&
                       (!strcmp(dep_manifest->language, "c") || !strcmp(dep_manifest->language, "python"));
        native_edge |= !strcmp(manifest->language, "swift") && !strcmp(dep_manifest->language, "objc");
        native_edge |= !strcmp(manifest->language, "objc") && !strcmp(dep_manifest->language, "c");
        if (strcmp(dep_manifest->language, manifest->language) != 0 && !native_edge) {
            errorf("dependency '%s' uses language '%s' (expected '%s' to match '%s')",
                   dep->name, dep_manifest->language, manifest->language, manifest->name);
            cfpkg_manifest_free(dep_manifest);
            free(dep_root);
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        if (dep_manifest->is_proc_macro) {
            /* Proc-macro crates are emulated by the Rust frontend; do not
             * compile their implementation or pull in their macro-only deps.
             * Record the extern crate name so the compiler can resolve imports
             * from the proc-macro crate generically. */
            const char *pm_name = dep->package ? dep->name
                                               : (dep_manifest->lib_name
                                                      ? dep_manifest->lib_name
                                                      : dep_manifest->name);
            if (graph_add_proc_macro(gs, pm_name, NULL) != 0) {
                cfpkg_manifest_free(dep_manifest);
                free(dep_root);
                errorf("out of memory");
                return 1;
            }
            cfpkg_manifest_free(dep_manifest);
            free(dep_root);
            free(dep_source_kind);
            free(dep_git_url);
            free(dep_git_rev);
            continue;
        }
        char *forced_crate;
        if (dep->package && !include_all_optional)
            forced_crate = crate_ident_dup(dep->name);
        else
            forced_crate = crate_ident_dup(dep_manifest->lib_name
                                               ? dep_manifest->lib_name
                                               : dep_manifest->name);
        if (!forced_crate) {
            errorf("out of memory");
            cfpkg_manifest_free(dep_manifest);
            free(dep_root);
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        if (gs->owned_count == gs->owned_cap) {
            size_t cap = gs->owned_cap ? gs->owned_cap * 2 : 8;
            CfPkgManifest **owned = (CfPkgManifest **)realloc(
                gs->owned, cap * sizeof(*owned));
            if (!owned) {
                errorf("out of memory");
                free(forced_crate);
                cfpkg_manifest_free(dep_manifest);
                free(dep_root);
                free(dep_names);
                free(dep_packages);
                return 1;
            }
            gs->owned = owned;
            gs->owned_cap = cap;
        }
        gs->owned[gs->owned_count++] = dep_manifest;
        size_t req_cap = dep->feature_count + active->dep_feature_spec_count;
        const char **dep_req = req_cap
                                   ? (const char **)calloc(req_cap,
                                                           sizeof(*dep_req))
                                   : NULL;
        if (req_cap && !dep_req) {
            errorf("out of memory");
            free(forced_crate);
            free(dep_root);
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        size_t dep_req_count = 0;
        for (size_t f = 0; f < dep->feature_count; f++) {
            int seen = 0;
            for (size_t k = 0; k < dep_req_count; k++) {
                if (!strcmp(dep_req[k], dep->features[f])) {
                    seen = 1;
                    break;
                }
            }
            if (!seen) dep_req[dep_req_count++] = dep->features[f];
        }
        size_t dep_name_len = strlen(dep->name);
        for (size_t sp = 0; sp < active->dep_feature_spec_count; sp++) {
            const char *spec = active->dep_feature_specs[sp];
            const char *slash = strchr(spec, '/');
            int weak = slash && slash > spec && slash[-1] == '?';
            size_t spec_dep_len = slash
                                      ? (size_t)(slash - spec) -
                                            (weak ? (size_t)1 : (size_t)0)
                                      : 0;
            if (!slash || spec_dep_len != dep_name_len ||
                memcmp(spec, dep->name, dep_name_len) != 0)
                continue;
            const char *feature_name = slash + 1;
            int seen = 0;
            for (size_t k = 0; k < dep_req_count; k++) {
                if (!strcmp(dep_req[k], feature_name)) {
                    seen = 1;
                    break;
                }
            }
            if (!seen) dep_req[dep_req_count++] = feature_name;
        }
        NodeFeatureRequest dep_request = {dep_req, dep_req_count,
                                          dep->default_features, 0};
        int dep_index = -1;
        int add_status = graph_add_node(
            pkg, dep_root, dep_manifest, 0, 1, 0, NULL, NULL,
            dep_source_kind, dep_git_url, dep_git_rev, forced_crate,
            NULL, include_all_optional, dep_request, &dep_index);
        free(dep_req);
        free(forced_crate);
        free(dep_source_kind);
        free(dep_git_url);
        free(dep_git_rev);
        free(dep_root);
        if (add_status != 0) {
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        dep_names[actual_deps] = gs->nodes[dep_index].crate_name;
        dep_packages[actual_deps] = gs->nodes[dep_index].package_name;
        actual_deps++;
    }
    if (self_lib) {
        int lib_index = -1;
        char *lib_crate = crate_ident_dup(manifest->lib_name
                                              ? manifest->lib_name
                                              : manifest->name);
        if (!lib_crate) {
            errorf("out of memory");
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        NodeFeatureRequest lib_request = {NULL, 0, 0, 0};
        int add_status = graph_add_node(
            pkg, root_abs, manifest, 0, 1, 0, NULL, NULL, "path", NULL, NULL,
            lib_crate, active, include_all_optional, lib_request, &lib_index);
        free(lib_crate);
        if (add_status != 0) {
            free(dep_names);
            free(dep_packages);
            return 1;
        }
        dep_names[actual_deps] = gs->nodes[lib_index].crate_name;
        dep_packages[actual_deps] = gs->nodes[lib_index].package_name;
        actual_deps++;
    }
    /* The node array may have moved while loading dependencies. */
    node = &gs->nodes[index];
    node->dep_names = dep_names;
    node->dep_package_names = dep_packages;
    node->dep_count = actual_deps;
    gs->states[index] = 2; /* loaded */
    if (is_root) pkg->graph.root_index = (size_t)index;
    *out_index = index;
    return 0;
}

static int build_package_graph(LoadedPackage *pkg, int include_dev,
                               int root_is_lib, const char *root_bin_name,
                               const char *root_bin_path,
                               const PackageActivation *root_activation,
                               int include_all_optional) {
    char *root_abs = normalize_abs_path(pkg->root);
    if (!root_abs) {
        errorf("out of memory");
        return 1;
    }
    int root_index = -1;
    NodeFeatureRequest root_request = {NULL, 0, 1, 0};
    int status = graph_add_node(pkg, root_abs, pkg->manifest, 1, root_is_lib,
                                include_dev, root_bin_name, root_bin_path,
                                "path", NULL, NULL,
                                NULL, root_activation, include_all_optional,
                                root_request, &root_index);
    free(root_abs);
    if (status != 0) return 1;
    pkg->graph.nodes = pkg->graph_storage.nodes;
    pkg->graph.node_count = pkg->graph_storage.node_count;
    pkg->graph.root_index = (size_t)root_index;
    pkg->graph.proc_macro_names = (const char *const *)pkg->graph_storage.proc_macro_names;
    pkg->graph.proc_macro_count = pkg->graph_storage.proc_macro_count;
    return 0;
}

static void reset_package_graph(LoadedPackage *pkg) {
    graph_storage_free(&pkg->graph_storage);
    memset(&pkg->graph, 0, sizeof(pkg->graph));
}

static int build_lock_graph(LoadedPackage *pkg, int include_dev) {
    reset_package_graph(pkg);
    if (pkg->manifest->has_lib)
        return build_package_graph(pkg, include_dev, 1, NULL, NULL, NULL, 1);
    const CfPkgBinary *bin = pkg->manifest->bin_count > 0
                                 ? &pkg->manifest->bins[0]
                                 : NULL;
    return build_package_graph(pkg, include_dev, 0,
                               bin ? bin->name : NULL,
                               bin ? bin->path : NULL, NULL, 1);
}

static void free_loaded(LoadedPackage *pkg) {
    graph_storage_free(&pkg->graph_storage);
    free(pkg->root);
    free(pkg->target_base);
    free(pkg->workspace_root);
    cfpkg_manifest_free(pkg->manifest);
    pkg->root = NULL;
    pkg->target_base = NULL;
    pkg->workspace_root = NULL;
    pkg->manifest = NULL;
    memset(&pkg->graph, 0, sizeof(pkg->graph));
}



static int wildcard_match(const char *pattern, const char *text) {
    if (!*pattern) return !*text;
    if (*pattern == '*') {
        while (pattern[1] == '*') pattern++;
        if (!pattern[1]) return 1;
        for (const char *t = text;; t++) {
            if (wildcard_match(pattern + 1, t)) return 1;
            if (!*t) break;
        }
        return 0;
    }
    if (*pattern == '?') return *text && wildcard_match(pattern + 1, text + 1);
    return *pattern == *text && wildcard_match(pattern + 1, text + 1);
}

static char *path_relative_to(const char *base_abs, const char *target_abs) {
    char *base = dup_text(base_abs, strlen(base_abs));
    char *target = dup_text(target_abs, strlen(target_abs));
    if (!base || !target) {
        free(base);
        free(target);
        return NULL;
    }
    size_t bcap = strlen(base) / 2 + 2, tcap = strlen(target) / 2 + 2;
    char **bparts = (char **)malloc(bcap * sizeof(*bparts));
    char **tparts = (char **)malloc(tcap * sizeof(*tparts));
    if (!bparts || !tparts) {
        free(base); free(target); free(bparts); free(tparts);
        return NULL;
    }
    size_t bn = 0, tn = 0;
    char *cur = base;
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        bparts[bn++] = cur;
        while (*cur && *cur != '/') cur++;
        if (*cur) *cur++ = '\0';
    }
    cur = target;
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        tparts[tn++] = cur;
        while (*cur && *cur != '/') cur++;
        if (*cur) *cur++ = '\0';
    }
    size_t common = 0;
    while (common < bn && common < tn && !strcmp(bparts[common], tparts[common]))
        common++;
    size_t out_len = 1;
    for (size_t i = common; i < bn; i++) out_len += 3;
    for (size_t i = common; i < tn; i++) out_len += strlen(tparts[i]) + 1;
    char *result = (char *)malloc(out_len + 2);
    if (!result) {
        free(bparts); free(tparts); free(base); free(target);
        return NULL;
    }
    char *w = result;
    if (common == bn && common == tn) {
        *w++ = '.';
    } else {
        for (size_t i = common; i < bn; i++) {
            if (w != result) *w++ = '/';
            memcpy(w, "..", 2);
            w += 2;
        }
        for (size_t i = common; i < tn; i++) {
            if (w != result) *w++ = '/';
            size_t l = strlen(tparts[i]);
            memcpy(w, tparts[i], l);
            w += l;
        }
    }
    *w = '\0';
    free(bparts); free(tparts); free(base); free(target);
    return result;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} DirList;

static int dirlist_append(DirList *list, const char *path) {
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        char **grown = (char **)realloc(list->items, cap * sizeof(*grown));
        if (!grown) return -1;
        list->items = grown;
        list->cap = cap;
    }
    char *copy = dup_text(path, strlen(path));
    if (!copy) return -1;
    list->items[list->count++] = copy;
    return 0;
}

static int dirlist_add(DirList *list, const char *path) {
    for (size_t i = 0; i < list->count; i++)
        if (!strcmp(list->items[i], path)) return 0;
    return dirlist_append(list, path);
}

static void dirlist_free(DirList *list) {
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int cmp_strings(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static void dirlist_sort(DirList *list) {
    if (list->count > 1)
        qsort(list->items, list->count, sizeof(*list->items), cmp_strings);
}

static int glob_walk_members(const char *cur_abs, const char *pattern_rest,
                             DirList *out, char *error, size_t error_size) {
    while (*pattern_rest == '/') pattern_rest++;
    if (!*pattern_rest) {
        char *manifest = package_manifest_path(cur_abs);
        if (!manifest) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        int ok = cfpkg_is_regular_file(manifest);
        free(manifest);
        if (ok && dirlist_add(out, cur_abs) != 0) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        return 0;
    }
    const char *slash = strchr(pattern_rest, '/');
    size_t seg_len = slash ? (size_t)(slash - pattern_rest) : strlen(pattern_rest);
    if (!seg_len || seg_len >= 256) {
        snprintf(error, error_size, "invalid workspace member pattern");
        return -1;
    }
    char seg[256];
    memcpy(seg, pattern_rest, seg_len);
    seg[seg_len] = '\0';
    const char *rest = slash ? slash + 1 : "";
    if (!strchr(seg, '*') && !strchr(seg, '?')) {
        char *child = join_path(cur_abs, seg);
        if (!child) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        int status = 0;
        if (cfpkg_is_directory(child))
            status = glob_walk_members(child, rest, out, error, error_size);
        free(child);
        return status;
    }
    DIR *dir = opendir(cur_abs);
    if (!dir) {
        if (errno == ENOENT) return 0;
        snprintf(error, error_size, "cannot open directory '%s': %s", cur_abs,
                 strerror(errno));
        return -1;
    }
    int status = 0;
    struct dirent *entry;
    while (status == 0 && (entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (entry->d_name[0] == '.') continue;
        if (!wildcard_match(seg, entry->d_name)) continue;
        char *child = join_path(cur_abs, entry->d_name);
        if (!child) {
            snprintf(error, error_size, "out of memory");
            status = -1;
            break;
        }
        if (cfpkg_is_directory(child))
            status = glob_walk_members(child, rest, out, error, error_size);
        free(child);
    }
    closedir(dir);
    return status;
}

static int load_manifest_at(const char *root_abs, CfPkgManifest **out,
                            char *error, size_t error_size) {
    char *manifest_path = package_manifest_path(root_abs);
    if (!manifest_path) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    char *source = NULL;
    size_t source_len = 0;
    char read_error[256];
    if (cfpkg_read_file(manifest_path, &source, &source_len, read_error,
                        sizeof(read_error)) != 0) {
        snprintf(error, error_size, "%s", read_error);
        free(manifest_path);
        return -1;
    }
    CfPkgManifestError merr;
    if (cfpkg_manifest_parse(source, source_len, out, &merr) != 0) {
        snprintf(error, error_size, "%s:%d:%d: error: %s", manifest_path,
                 merr.line, merr.column, merr.message);
        free(source);
        free(manifest_path);
        return -1;
    }
    free(source);
    free(manifest_path);
    return 0;
}

static int expand_workspace_members(const char *ws_root_abs,
                                    const CfPkgManifest *ws,
                                    char ***out_dirs, size_t *out_count,
                                    char *error, size_t error_size) {
    char *root = normalize_abs_path(ws_root_abs);
    if (!root) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    DirList matches;
    memset(&matches, 0, sizeof(matches));
    for (size_t i = 0; i < ws->workspace.member_count; i++) {
        if (glob_walk_members(root, ws->workspace.members[i], &matches, error,
                              error_size) != 0) {
            dirlist_free(&matches);
            free(root);
            return -1;
        }
    }
    DirList filtered;
    memset(&filtered, 0, sizeof(filtered));
    for (size_t i = 0; i < matches.count; i++) {
        char *rel = path_relative_to(root, matches.items[i]);
        if (!rel) {
            snprintf(error, error_size, "out of memory");
            dirlist_free(&matches);
            dirlist_free(&filtered);
            free(root);
            return -1;
        }
        int excluded = 0;
        for (size_t j = 0; j < ws->workspace.exclude_count; j++) {
            if (wildcard_match(ws->workspace.exclude[j], rel)) {
                excluded = 1;
                break;
            }
        }
        if (!excluded && dirlist_add(&filtered, matches.items[i]) != 0) {
            snprintf(error, error_size, "out of memory");
            free(rel);
            dirlist_free(&matches);
            dirlist_free(&filtered);
            free(root);
            return -1;
        }
        free(rel);
    }
    dirlist_free(&matches);
    dirlist_sort(&filtered);
    if (filtered.count == 0) {
        snprintf(error, error_size, "workspace '%s' has no member packages", root);
        dirlist_free(&filtered);
        free(root);
        return -1;
    }
    free(root);
    *out_dirs = filtered.items;
    *out_count = filtered.count;
    return 0;
}

static int workspace_select_dirs(const char *ws_root_abs,
                                  const CfPkgManifest *ws, int use_defaults,
                                  char ***out_dirs, size_t *out_count,
                                  char *error, size_t error_size) {
    char *root = normalize_abs_path(ws_root_abs);
    if (!root) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    char **expanded = NULL;
    size_t expanded_count = 0;
    if (expand_workspace_members(ws_root_abs, ws, &expanded, &expanded_count,
                                 error, error_size) != 0) {
        free(root);
        return -1;
    }
    DirList candidates;
    memset(&candidates, 0, sizeof(candidates));
    for (size_t i = 0; i < expanded_count; i++) {
        if (dirlist_add(&candidates, expanded[i]) != 0) {
            snprintf(error, error_size, "out of memory");
            for (size_t j = 0; j < expanded_count; j++) free(expanded[j]);
            free(expanded);
            dirlist_free(&candidates);
            free(root);
            return -1;
        }
        free(expanded[i]);
    }
    free(expanded);
    if (ws->has_package && dirlist_add(&candidates, root) != 0) {
        snprintf(error, error_size, "out of memory");
        dirlist_free(&candidates);
        free(root);
        return -1;
    }
    int filter = use_defaults && ws->workspace.default_member_count > 0;
    DirList selected;
    memset(&selected, 0, sizeof(selected));
    for (size_t i = 0; i < candidates.count; i++) {
        int keep = !filter;
        char *rel = NULL;
        if (filter) {
            rel = path_relative_to(root, candidates.items[i]);
            if (!rel) {
                snprintf(error, error_size, "out of memory");
                dirlist_free(&candidates);
                dirlist_free(&selected);
                free(root);
                return -1;
            }
            for (size_t p = 0; p < ws->workspace.default_member_count; p++) {
                if (wildcard_match(ws->workspace.default_members[p], rel)) {
                    keep = 1;
                    break;
                }
            }
            free(rel);
        }
        if (keep && dirlist_add(&selected, candidates.items[i]) != 0) {
            snprintf(error, error_size, "out of memory");
            dirlist_free(&candidates);
            dirlist_free(&selected);
            free(root);
            return -1;
        }
    }
    dirlist_free(&candidates);
    dirlist_sort(&selected);
    free(root);
    if (selected.count == 0) {
        snprintf(error, error_size,
                 "workspace default-members did not match any member packages");
        dirlist_free(&selected);
        return -1;
    }
    *out_dirs = selected.items;
    *out_count = selected.count;
    return 0;
}

static char *discover_workspace_root(const char *pkg_root_abs,
                                     const CfPkgManifest *pkg_manifest) {
    if (pkg_manifest->has_workspace) {
        char *copy = dup_text(pkg_root_abs, strlen(pkg_root_abs));
        return copy;
    }
    char *dir = dup_text(pkg_root_abs, strlen(pkg_root_abs));
    if (!dir) return NULL;
    for (;;) {
        size_t len = strlen(dir);
        if (len == 0 || !strcmp(dir, "/")) break;
        char *slash = strrchr(dir, '/');
        if (!slash) break;
        if (slash == dir) dir[1] = '\0';
        else *slash = '\0';
        char *manifest_path = package_manifest_path(dir);
        if (!manifest_path) break;
        int has_manifest = cfpkg_is_regular_file(manifest_path);
        free(manifest_path);
        if (!has_manifest) continue;
        CfPkgManifest *candidate = NULL;
        char error[256];
        if (load_manifest_at(dir, &candidate, error, sizeof(error)) != 0)
            continue;
        if (candidate->has_workspace) {
            char **dirs = NULL;
            size_t count = 0;
            int ok = expand_workspace_members(dir, candidate, &dirs, &count,
                                              error, sizeof(error)) == 0;
            if (ok) {
                for (size_t i = 0; i < count && ok; i++) {
                    char *member = normalize_abs_path(dirs[i]);
                    if (member && !strcmp(member, pkg_root_abs)) {
                        cfpkg_manifest_free(candidate);
                        for (size_t j = 0; j < count; j++) free(dirs[j]);
                        free(dirs);
                        return dir;
                    }
                    free(member);
                }
                for (size_t i = 0; i < count; i++) free(dirs[i]);
                free(dirs);
            }
        }
        cfpkg_manifest_free(candidate);
    }
    free(dir);
    return NULL;
}

static void sha_update_text(CfPkgSha256 *ctx, const char *text) {
    cfpkg_sha256_update(ctx, text, strlen(text));
    cfpkg_sha256_update(ctx, "\0", 1);
}

static int sha_hash_file(CfPkgSha256 *ctx, const char *path, char *error,
                         size_t error_size) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        snprintf(error, error_size, "cannot read '%s': %s", path,
                 strerror(errno));
        return -1;
    }
    unsigned char buffer[8192];
    size_t got;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0)
        cfpkg_sha256_update(ctx, buffer, got);
    if (ferror(file)) {
        snprintf(error, error_size, "cannot read '%s': %s", path,
                 strerror(errno));
        fclose(file);
        return -1;
    }
    fclose(file);
    return 0;
}

/* The watch loop shares the cache's input traversal, but hashes metadata
 * instead of reading every source file at every poll. */
static void format_stat_fingerprint(const struct stat *st, char *buf,
                                    size_t buf_size) {
#ifdef _WIN32
    snprintf(buf, buf_size, "%lld:%lld:%lld:%lld:%ld:%lld:%ld",
             (long long)st->st_dev, (long long)st->st_ino, (long long)st->st_size,
             (long long)st->st_mtime, 0L, (long long)st->st_ctime, 0L);
#else
#ifdef __APPLE__
    const struct timespec mt = st->st_mtimespec, ct = st->st_ctimespec;
#else
    const struct timespec mt = st->st_mtim, ct = st->st_ctim;
#endif
    snprintf(buf, buf_size, "%lld:%lld:%lld:%lld:%ld:%lld:%ld",
             (long long)st->st_dev, (long long)st->st_ino,
             (long long)st->st_size, (long long)mt.tv_sec, mt.tv_nsec,
             (long long)ct.tv_sec, ct.tv_nsec);
#endif
}

static void sha_hash_stat(CfPkgSha256 *ctx, const struct stat *st) {
    char buf[192];
    format_stat_fingerprint(st, buf, sizeof(buf));
    sha_update_text(ctx, buf);
}

static int hash_directory(CfPkgSha256 *ctx, const char *root, const DirList *ignore,
                         const char *rel, int watch, char *error,
                         size_t error_size) {
    char *dir_path = rel && rel[0] ? join_path(root, rel) : dup_text(root, strlen(root));
    if (!dir_path) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    DIR *dir = opendir(dir_path);
    if (!dir) {
        if (watch && errno == ENOENT) {
            free(dir_path);
            return 0;
        }
        snprintf(error, error_size, "cannot open directory '%s': %s", dir_path,
                 strerror(errno));
        free(dir_path);
        return -1;
    }
    DirList names;
    memset(&names, 0, sizeof(names));
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (dirlist_append(&names, entry->d_name) != 0) {
            snprintf(error, error_size, "out of memory");
            closedir(dir);
            free(dir_path);
            dirlist_free(&names);
            return -1;
        }
    }
    closedir(dir);
    dirlist_sort(&names);
    int status = 0;
    for (size_t i = 0; i < names.count && status == 0; i++) {
        const char *name = names.items[i];
        int at_root = !rel || !rel[0];
        if (watch && at_root && !strcmp(name, "compile_commands.json")) continue;
        if (!strcmp(name, "target") || !strcmp(name, "cfpkg.lock")) {
            if (at_root) continue;
            char *manifest = package_manifest_path(dir_path);
            if (!manifest) {
                snprintf(error, error_size, "out of memory");
                status = -1;
                break;
            }
            int package_root = cfpkg_is_regular_file(manifest);
            free(manifest);
            if (package_root) continue;
        }
        if (!strcmp(name, ".git")) continue;
        char *child_rel = (!rel || !rel[0]) ? dup_text(name, strlen(name))
                                            : join_path(rel, name);
        char *child_abs = join_path(dir_path, name);
        if (!child_rel || !child_abs) {
            snprintf(error, error_size, "out of memory");
            free(child_rel);
            free(child_abs);
            status = -1;
            break;
        }
        int excluded = 0;
        for (size_t j = 0; j < ignore->count; j++) {
            if (!strcmp(child_rel, ignore->items[j])) {
                excluded = 1;
                break;
            }
        }
        struct stat st;
        if (!excluded && lstat(child_abs, &st) == 0) {
            /* Follow links to files, never to directories (which can cycle). */
            if (S_ISLNK(st.st_mode)) {
                if (stat(child_abs, &st) != 0 || !S_ISREG(st.st_mode))
                    st.st_mode = 0;
            }
            if (S_ISDIR(st.st_mode)) {
                sha_update_text(ctx, "D");
                sha_update_text(ctx, child_rel);
                status = hash_directory(ctx, root, ignore, child_rel, watch, error, error_size);
            } else if (S_ISREG(st.st_mode)) {
                sha_update_text(ctx, "F");
                sha_update_text(ctx, child_rel);
                char size_buf[32];
                snprintf(size_buf, sizeof(size_buf), "%lld",
                         (long long)st.st_size);
                sha_update_text(ctx, size_buf);
                if (watch) sha_hash_stat(ctx, &st);
                else status = sha_hash_file(ctx, child_abs, error, error_size);
            }
        }
        free(child_rel);
        free(child_abs);
    }
    dirlist_free(&names);
    free(dir_path);
    return status;
}

/* Explicit package inputs use filename globs, never recursive discovery. */
static int expand_input(const char *root, const char *pattern, DirList *files,
                        char *error, size_t error_size) {
    const char *name = base_name(pattern);
    if (!strpbrk(name, "*?")) return dirlist_append(files, pattern);
    size_t prefix = (size_t)(name - pattern);
    char *relative = dup_text(pattern, prefix);
    char *dir = relative ? join_path(root, relative) : NULL;
    if (!dir) { free(relative); return -1; }
    DIR *stream = opendir(dir);
    int status = 0;
    if (!stream && errno != ENOENT) {
        snprintf(error, error_size, "cannot list '%s': %s", dir, strerror(errno));
        status = -1;
    }
    struct dirent *entry;
    while (stream && (entry = readdir(stream))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
            !wildcard_match(name, entry->d_name)) continue;
        char *path = prefix ? join_path(relative, entry->d_name)
                            : dup_text(entry->d_name, strlen(entry->d_name));
        if (!path || dirlist_append(files, path) != 0) status = -1;
        free(path);
        if (status) break;
    }
    if (stream) closedir(stream);
    free(relative);
    free(dir);
    return status;
}

/* Each record contains a path + stat identity and the content digest.
 * A trailing checksum detects torn or corrupt cache files. Only content
 * digests participate in the portable package checksum. */
typedef struct {
    unsigned char key[32], digest[32];
} InputStamp;

static int cfpkg_cache_disabled(void);

static int compare_input_stamp(const void *a, const void *b) {
    return memcmp(a, b, sizeof(((InputStamp *)0)->key));
}

static void stamp_checksum(const InputStamp *items, size_t count, unsigned char sum[32]) {
    CfPkgSha256 hash;
    cfpkg_sha256_init(&hash);
    cfpkg_sha256_update(&hash, items, count * sizeof(*items));
    cfpkg_sha256_final(&hash, sum);
}

static InputStamp *read_input_stamps(const char *path, size_t *count) {
    char *data = NULL, ignored[128];
    size_t size;
    if (cfpkg_read_file(path, &data, &size, ignored, sizeof(ignored))) return NULL;
    if (size >= 32 && (size - 32) % sizeof(InputStamp) == 0) {
        size_t n = (size - 32) / sizeof(InputStamp);
        unsigned char sum[32];
        stamp_checksum((InputStamp *)data, n, sum);
        if (!memcmp(sum, data + size - 32, 32)) {
            *count = n;
            return (InputStamp *)data;
        }
    }
    free(data);
    return NULL;
}

static void save_input_stamps(const char *root, const char *path,
                              InputStamp *items, size_t count) {
    char *dir = join_path(root, "target/cfg");
    char ignored[128];
    if (dir && !cfpkg_mkdir_p(dir, ignored, sizeof(ignored))) {
        qsort(items, count, sizeof(*items), compare_input_stamp);
        stamp_checksum(items, count, items[count].key);
        cfpkg_write_file_atomic(path, (const char *)items, count * sizeof(*items) + 32,
                                ignored, sizeof(ignored));
    }
    free(dir);
}

static int hash_declared_inputs(CfPkgSha256 *ctx, const char *root,
                                const CfPkgManifest *m, int watch,
                                char *error, size_t error_size) {
    DirList files = {0};
    InputStamp *previous = NULL, *items = NULL;
    size_t count = 0, old_count = 0, hits = 0;
    char *cache = NULL;
    int status = -1;
    if (dirlist_append(&files, cfpkg_manifest_name(root)) ||
        (m->lib_path && dirlist_append(&files, m->lib_path)) ||
        (m->build_script_path && dirlist_append(&files, m->build_script_path))) goto done;
    for (size_t i = 0; i < m->bin_count; i++) {
        if (dirlist_append(&files, m->bins[i].path)) goto done;
        for (size_t j = 0; j < m->bins[i].extra_source_count; j++)
            if (dirlist_append(&files, m->bins[i].extra_sources[j])) goto done;
    }
    for (size_t i = 0; i < m->input_count; i++)
        if (expand_input(root, m->inputs[i], &files, error, error_size)) goto done;
    dirlist_sort(&files);
#ifndef _WIN32
    /* Windows stat timestamps have only second resolution. */
    if (!watch && !cfpkg_cache_disabled()) {
        cache = join_path(root, "target/cfg/inputs-v1");
        if (cache) {
            previous = read_input_stamps(cache, &old_count);
            items = calloc(files.count + 1, sizeof(*items));
        }
    }
#endif
    sha_update_text(ctx, "cfpkg-inputs-v1");
    for (size_t i = 0; i < files.count; i++) {
        const char *rel = files.items[i];
        if ((i && !strcmp(rel, files.items[i-1])) || !strcmp(rel, "cfpkg.lock")) continue;
        char *path = join_path(root, rel);
        if (!path) goto done;
        struct stat st;
        if (stat(path, &st) != 0) {
            if (errno == ENOENT) { free(path); continue; }
            snprintf(error, error_size, "cannot stat '%s': %s", path, strerror(errno));
            free(path);
            goto done;
        }
        if (!S_ISREG(st.st_mode)) { free(path); continue; }
        sha_update_text(ctx, rel);
        if (watch) sha_hash_stat(ctx, &st);
        else {
            InputStamp scratch;
            InputStamp *item = items ? &items[count] : &scratch;
            const InputStamp *hit = NULL;
            CfPkgSha256 hash;
            if (items) {
                cfpkg_sha256_init(&hash);
                sha_update_text(&hash, rel);
                sha_hash_stat(&hash, &st);
                cfpkg_sha256_final(&hash, item->key);
                if (old_count)
                    hit = bsearch(item, previous, old_count, sizeof(*previous), compare_input_stamp);
            }
            if (hit) {
                memcpy(item->digest, hit->digest, sizeof(item->digest));
                hits++;
            } else {
                cfpkg_sha256_init(&hash);
                if (sha_hash_file(&hash, path, error, error_size)) { free(path); goto done; }
                cfpkg_sha256_final(&hash, item->digest);
            }
            cfpkg_sha256_update(ctx, item->digest, sizeof(item->digest));
            count++;
        }
        free(path);
    }
    if (items && (hits != count || old_count != count))
        save_input_stamps(root, cache, items, count);
    if (!watch && getenv("CFPKG_TRACE_INPUTS"))
        fprintf(stderr, "cfpkg: %s: %zu inputs, %zu reused, %zu hashed\n",
                root, count, hits, count - hits);
    status = 0;
done:
    free(previous);
    free(items);
    free(cache);
    dirlist_free(&files);
    return status;
}

/* Prune literal package-relative paths before opening directories.
 * The ignore file itself remains an input, including in watch mode. */
static int sha_hash_tree(CfPkgSha256 *ctx, const char *root, int watch,
                         char *error, size_t error_size) {
    /* Scans also cover non-package paths such as build script output. */
    CfPkgManifest *m = NULL;
    char ignored[256];
    if (load_manifest_at(root, &m, ignored, sizeof(ignored)) == 0) {
        if (m->input_count) {
            int result = hash_declared_inputs(ctx, root, m, watch, error, error_size);
            cfpkg_manifest_free(m);
            return result;
        }
        cfpkg_manifest_free(m);
    }
    char *path = join_path(root, ".cfpkgignore");
    DirList ignore = {0};
    char *data = NULL;
    int status = -1;
    if (!path) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    if (cfpkg_is_regular_file(path)) {
        size_t length;
        if (cfpkg_read_file(path, &data, &length, error, error_size) != 0) goto done;
        for (char *line = data, *next; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = 0;
            if (*line == '#') continue;
            if (*line == '/') line++;
            size_t n = strlen(line);
            if (n && line[n - 1] == '\r') line[--n] = 0;
            if (n && line[n - 1] == '/') line[--n] = 0;
            if (!n || !strcmp(line, ".cfpkgignore")) continue;
            if (dirlist_append(&ignore, line) != 0) {
                snprintf(error, error_size, "out of memory");
                goto done;
            }
        }
    }
    status = hash_directory(ctx, root, &ignore, "", watch, error, error_size);
done:
    free(path);
    free(data);
    dirlist_free(&ignore);
    return status;
}

static int package_tree_checksum(const char *root_abs, char hex[65],
                                 char *error, size_t error_size) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    if (sha_hash_tree(&ctx, root_abs, 0, error, error_size) != 0) return -1;
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, hex);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Lockfile                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name;
    char *version;
    char *rel_path;
    char *source;
    char *git;
    char *git_rev;
    char checksum[65];
    char **deps;
    size_t dep_count;
} LockEntry;

typedef struct {
    LockEntry *items;
    size_t count;
    size_t cap;
} LockEntries;

static void lock_entries_free(LockEntries *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].name);
        free(list->items[i].version);
        free(list->items[i].rel_path);
        free(list->items[i].source);
        free(list->items[i].git);
        free(list->items[i].git_rev);
        for (size_t j = 0; j < list->items[i].dep_count; j++)
            free(list->items[i].deps[j]);
        free(list->items[i].deps);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int cmp_names(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static int cmp_lock_entries(const void *a, const void *b) {
    const LockEntry *la = (const LockEntry *)a;
    const LockEntry *lb = (const LockEntry *)b;
    int c = strcmp(la->name, lb->name);
    if (c) return c;
    return strcmp(la->rel_path, lb->rel_path);
}

static int lock_collect_node(LockEntries *list, const CfPkgPackageNode *node,
                             const char *lock_dir_abs, char *error,
                             size_t error_size) {
    char *rel = path_relative_to(lock_dir_abs, node->root);
    if (!rel) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (!strcmp(list->items[i].rel_path, rel)) {
            free(rel);
            return 0;
        }
    }
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        LockEntry *grown = (LockEntry *)realloc(list->items,
                                                 cap * sizeof(*grown));
        if (!grown) {
            free(rel);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        list->items = grown;
        list->cap = cap;
    }
    LockEntry *entry = &list->items[list->count++];
    memset(entry, 0, sizeof(*entry));
    entry->name = dup_text(node->package_name, strlen(node->package_name));
    entry->version = dup_text(node->version, strlen(node->version));
    entry->rel_path = rel;
    entry->source = dup_text(node->source_kind ? node->source_kind : "path",
                             strlen(node->source_kind ? node->source_kind : "path"));
    entry->git = node->source_git ? dup_text(node->source_git, strlen(node->source_git)) : NULL;
    entry->git_rev = node->source_rev ? dup_text(node->source_rev, strlen(node->source_rev)) : NULL;
    if (!entry->name || !entry->version || !entry->source) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    if (node->manifest && node->manifest->input_count) {
        CfPkgSha256 hash;
        unsigned char digest[32];
        cfpkg_sha256_init(&hash);
        if (hash_declared_inputs(&hash, node->root, node->manifest, 0,
                                 error, error_size)) return -1;
        cfpkg_sha256_final(&hash, digest);
        cfpkg_sha256_hex(digest, entry->checksum);
    } else if (package_tree_checksum(node->root, entry->checksum, error,
                                     error_size) != 0) return -1;
    if (node->dep_count) {
        entry->deps = (char **)calloc(node->dep_count, sizeof(*entry->deps));
        if (!entry->deps) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        for (size_t i = 0; i < node->dep_count; i++) {
            const char *dep_name = node->dep_package_names
                                       ? node->dep_package_names[i]
                                       : node->dep_names[i];
            entry->deps[i] = dup_text(dep_name, strlen(dep_name));
            if (!entry->deps[i]) {
                snprintf(error, error_size, "out of memory");
                return -1;
            }
            entry->dep_count++;
        }
        qsort(entry->deps, entry->dep_count, sizeof(*entry->deps), cmp_names);
        size_t unique = 0;
        for (size_t i = 0; i < entry->dep_count; i++) {
            if (unique > 0 && !strcmp(entry->deps[unique - 1], entry->deps[i])) {
                free(entry->deps[i]);
                continue;
            }
            entry->deps[unique++] = entry->deps[i];
        }
        entry->dep_count = unique;
    }
    return 0;
}

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int failed;
} CmdText;
static int cmd_text_append(CmdText *buf, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        buf->failed = 1;
        va_end(args);
        return -1;
    }
    size_t need = buf->length + (size_t)needed + 1;
    if (need > buf->capacity) {
        size_t cap = buf->capacity ? buf->capacity : 512;
        while (cap < need) cap *= 2;
        char *grown = (char *)realloc(buf->data, cap);
        if (!grown) {
            buf->failed = 1;
            va_end(args);
            return -1;
        }
        buf->data = grown;
        buf->capacity = cap;
    }
    vsnprintf(buf->data + buf->length, buf->capacity - buf->length, fmt, args);
    buf->length += (size_t)needed;
    va_end(args);
    return 0;
}

static int cmd_text_append_quoted(CmdText *buf, const char *text) {
    if (cmd_text_append(buf, "\"") != 0) return -1;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') {
            if (cmd_text_append(buf, "\\%c", *p) != 0) return -1;
        } else if (*p < 0x20 || *p == 0x7f) {
            if (cmd_text_append(buf, "\\u%04X", *p) != 0) return -1;
        } else {
            if (cmd_text_append(buf, "%c", *p) != 0) return -1;
        }
    }
    return cmd_text_append(buf, "\"");
}

static int write_if_changed(const char *path, const char *data, size_t length,
                            char *error, size_t error_size) {
    char *existing = NULL;
    size_t existing_len = 0;
    char read_error[160];
    if (cfpkg_read_file(path, &existing, &existing_len, read_error,
                        sizeof(read_error)) == 0) {
        int same = existing_len == length &&
                   (length == 0 || memcmp(existing, data, length) == 0);
        free(existing);
        if (same) return 0;
    }
    return cfpkg_write_file(path, data, length, error, error_size);
}

static int write_lockfile_entries(const char *lock_dir_abs, LockEntries *list,
                                  char *error, size_t error_size) {
    if (list->count > 1)
        qsort(list->items, list->count, sizeof(*list->items), cmp_lock_entries);
    CmdText text;
    memset(&text, 0, sizeof(text));
    if (cmd_text_append(&text,
                        "# This file is generated by cfpkg. Do not edit manually.\n"
                        "version = 1\n") != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < list->count; i++) {
        LockEntry *entry = &list->items[i];
        if (cmd_text_append(&text, "\n[[package]]\nname = ") != 0 ||
            cmd_text_append_quoted(&text, entry->name) != 0 ||
            cmd_text_append(&text, "\nversion = ") != 0 ||
            cmd_text_append_quoted(&text, entry->version) != 0 ||
            cmd_text_append(&text, "\npath = ") != 0 ||
            cmd_text_append_quoted(&text, entry->rel_path) != 0 ||
            (entry->source && strcmp(entry->source, "path") != 0 &&
             (cmd_text_append(&text, "\nsource = ") != 0 ||
              cmd_text_append_quoted(&text, entry->source) != 0)) ||
            (entry->git &&
             (cmd_text_append(&text, "\ngit = ") != 0 ||
              cmd_text_append_quoted(&text, entry->git) != 0)) ||
            (entry->git_rev &&
             (cmd_text_append(&text, "\nrev = ") != 0 ||
              cmd_text_append_quoted(&text, entry->git_rev) != 0)) ||
            cmd_text_append(&text, "\nchecksum = ") != 0 ||
            cmd_text_append_quoted(&text, entry->checksum) != 0 ||
            cmd_text_append(&text, "\ndeps = [") != 0) {
            free(text.data);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        for (size_t j = 0; j < entry->dep_count; j++) {
            if ((j && cmd_text_append(&text, ", ") != 0) ||
                cmd_text_append_quoted(&text, entry->deps[j]) != 0) {
                free(text.data);
                snprintf(error, error_size, "out of memory");
                return -1;
            }
        }
        if (cmd_text_append(&text, "]\n") != 0) {
            free(text.data);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
    }
    char *path = join_path(lock_dir_abs, "cfpkg.lock");
    if (!path) {
        free(text.data);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int status = write_if_changed(path, text.data ? text.data : "", text.length,
                                  error, error_size);
    free(path);
    free(text.data);
    return status;
}

static int load_package(LoadedPackage *out);
static int write_lockfile_for_graph(const char *lock_dir_abs, char root_checksum[65],
                                    const CfPkgPackageGraph *graph,
                                    char *error, size_t error_size) {
    LockEntries list;
    memset(&list, 0, sizeof(list));
    for (size_t i = 0; i < graph->node_count; i++) {
        if (lock_collect_node(&list, &graph->nodes[i], lock_dir_abs, error,
                              error_size) != 0) {
            lock_entries_free(&list);
            return -1;
        }
    }
    for (size_t i = 0; i < list.count; i++) {
        if (!strcmp(list.items[i].rel_path, ".")) {
            memcpy(root_checksum, list.items[i].checksum, 65);
            break;
        }
    }
    int status = write_lockfile_entries(lock_dir_abs, &list, error, error_size);
    lock_entries_free(&list);
    return status;
}

static int write_workspace_lockfile(const char *ws_root_abs, char *error,
                                    size_t error_size) {
    char *root = normalize_abs_path(ws_root_abs);
    if (!root) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    CfPkgManifest *ws_manifest = NULL;
    if (load_manifest_at(root, &ws_manifest, error, error_size) != 0) {
        free(root);
        return -1;
    }
    char **member_dirs = NULL;
    size_t member_count = 0;
    if (expand_workspace_members(root, ws_manifest, &member_dirs,
                                 &member_count, error, error_size) != 0) {
        cfpkg_manifest_free(ws_manifest);
        free(root);
        return -1;
    }
    LockEntries list;
    memset(&list, 0, sizeof(list));
    int status = 0;
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) {
        snprintf(error, error_size, "cannot determine current directory: %s",
                 strerror(errno));
        status = -1;
    }
    for (size_t i = 0; i < member_count && status == 0; i++) {
        if (chdir(member_dirs[i]) != 0) {
            snprintf(error, error_size, "cannot enter '%s': %s",
                     member_dirs[i], strerror(errno));
            status = -1;
            break;
        }
        LoadedPackage member;
        if (load_package(&member) != 0) {
            snprintf(error, error_size, "failed to load workspace member '%s'",
                     member_dirs[i]);
            status = -1;
        } else {
            if (build_lock_graph(&member, 1) != 0) {
                snprintf(error, error_size, "failed to resolve workspace member '%s'",
                         member_dirs[i]);
                status = -1;
            }
            for (size_t j = 0; status == 0 && j < member.graph.node_count; j++)
                status = lock_collect_node(&list, &member.graph.nodes[j], root,
                                           error, error_size);
            free_loaded(&member);
        }
        if (restore_cwd(cwd, error, error_size) != 0) status = -1;
    }
    if (status == 0)
        status = write_lockfile_entries(root, &list, error, error_size);
    lock_entries_free(&list);
    for (size_t i = 0; i < member_count; i++) free(member_dirs[i]);
    free(member_dirs);
    cfpkg_manifest_free(ws_manifest);
    free(root);
    return status;
}

static int update_lockfile_for_package(LoadedPackage *pkg, char *error,
                                       size_t error_size) {
    if (g_suppress_lockfile) return 0;
    if (pkg->workspace_root)
        return write_workspace_lockfile(pkg->workspace_root, error, error_size);
    return write_lockfile_for_graph(pkg->target_base, pkg->root_checksum, &pkg->graph, error,
                                    error_size);
}

static int load_package(LoadedPackage *out) {
    memset(out, 0, sizeof(*out));
    char error[512];
    out->root = cfpkg_find_package_root(error, sizeof(error));
    if (!out->root) {
        errorf("%s", error);
        return 1;
    }
    char *manifest_path = package_manifest_path(out->root);
    if (!manifest_path) {
        errorf("out of memory");
        free_loaded(out);
        return 1;
    }
    char *source = NULL;
    size_t source_len = 0;
    if (cfpkg_read_file(manifest_path, &source, &source_len, error,
                        sizeof(error)) != 0) {
        errorf("%s", error);
        free(manifest_path);
        free_loaded(out);
        return 1;
    }
    CfPkgManifestError manifest_error;
    if (cfpkg_manifest_parse(source, source_len, &out->manifest,
                             &manifest_error) != 0) {
        fprintf(stderr, "%s:%d:%d: error: %s\n", base_name(manifest_path),
                manifest_error.line, manifest_error.column,
                manifest_error.message);
        free(source);
        free(manifest_path);
        free_loaded(out);
        return 1;
    }
    free(source);
    free(manifest_path);
    if (chdir(out->root) != 0) {
        errorf("cannot enter package directory '%s': %s", out->root,
               strerror(errno));
        free_loaded(out);
        return 1;
    }
    char *pkg_abs = normalize_abs_path(out->root);
    if (!pkg_abs) {
        errorf("out of memory");
        free_loaded(out);
        return 1;
    }
    char *ws_root = discover_workspace_root(pkg_abs, out->manifest);
    if (ws_root) {
        out->workspace_root = dup_text(ws_root, strlen(ws_root));
        out->target_base = ws_root;
        free(pkg_abs);
        if (!out->workspace_root) {
            errorf("out of memory");
            free_loaded(out);
            return 1;
        }
    } else {
        out->target_base = pkg_abs;
    }
    return 0;
}

static int resolve_profile(const CfPkgManifest *manifest, const char *name,
                           CfPkgProfile *effective, char *error,
                           size_t error_size) {
    const CfPkgProfile *stored = cfpkg_manifest_find_profile(manifest, name);
    int builtin = !strcmp(name, "dev") || !strcmp(name, "release");
    if (!builtin && !stored) {
        snprintf(error, error_size,
                 "unknown profile '%s' (built-in profiles: dev, release)",
                 name);
        return -1;
    }
    memset(effective, 0, sizeof(*effective));
    effective->name = (char *)name;
    effective->debug = !strcmp(name, "dev");
    if (stored) {
        if (stored->debug_set) effective->debug = stored->debug;
        effective->flags = stored->flags;
        effective->flag_count = stored->flag_count;
    }
    return 0;
}

/* File-scope compound literals keep each flag array alive for the build. */
#define RUST_BARE(t) {t, "bare", (char *[]){"--target=" t}, 1, NULL, 0}
static const CfPkgTarget rust_bare_targets[] = {
    RUST_BARE("riscv32imc-unknown-none-elf"),
    RUST_BARE("riscv32imac-unknown-none-elf"),
    RUST_BARE("xtensa-esp32-none-elf"),
    RUST_BARE("xtensa-esp32s2-none-elf"),
    RUST_BARE("xtensa-esp32s3-none-elf"),
    RUST_BARE("esp32c2"), RUST_BARE("esp32c3"), RUST_BARE("esp32c5"),
    RUST_BARE("esp32c6"), RUST_BARE("esp32c61"), RUST_BARE("bl616"),
};
#undef RUST_BARE

static const CfPkgTarget k_host_target = {"host", "native", NULL, 0, NULL, 0};

typedef struct {
    const char *names[256];
    size_t count;
    PackageActivation activation;
} FeatureSet;

typedef struct {
    int is_lib;
    const char *name;
    const char *path;
    int watch;
} BuildSpec;

static const CfPkgTarget *resolve_target(const CfPkgManifest *manifest,
                                         const char *name, char *error,
                                         size_t error_size) {
    const CfPkgTarget *configured = cfpkg_manifest_find_target(manifest, name);
    if (configured) return configured;
    if (!strcmp(name, "host")) return &k_host_target;
    /* These targets compile a whole Rust graph into a freestanding ELF.
     * The host object linker must not be used for multi-crate images. */
    if (!strcmp(manifest->language, "rust")) {
        for (size_t i = 0; i < sizeof(rust_bare_targets) / sizeof(rust_bare_targets[0]); i++)
            if (!strcmp(name, rust_bare_targets[i].name)) return &rust_bare_targets[i];
    }
    /* Native Objective-C packages can target either Mac ABI without an SDK.
     * Keep explicit manifest targets authoritative, including Clang builds. */
    if (!strcmp(manifest->language, "objc")) {
        static char *arm[] = {"--target=arm64-macos", "--objc-compiler=cfabric", "--linker=cfabric"};
        static char *intel[] = {"--target=x86_64-macos", "--objc-compiler=cfabric", "--linker=cfabric"};
        static const CfPkgTarget mac[] = {
            {"arm64-macos", "native", arm, 3, NULL, 0},
            {"x86_64-macos", "native", intel, 3, NULL, 0},
        };
        for (size_t i = 0; i < sizeof(mac) / sizeof(mac[0]); i++)
            if (!strcmp(name, mac[i].name)) return &mac[i];
    }
    if (manifest->target_count) {
        size_t used = (size_t)snprintf(error, error_size,
                                       "unknown target '%s' (available: host",
                                       name);
        for (size_t i = 0; i < manifest->target_count &&
                           used + 4 < error_size; i++) {
            int n = snprintf(error + used, error_size - used, ", %s",
                             manifest->targets[i].name);
            if (n > 0) used += (size_t)n;
            if (used >= error_size) used = error_size - 1;
        }
        if (used + 2 < error_size) {
            snprintf(error + used, error_size - used, ")");
        }
    } else {
        snprintf(error, error_size, "unknown target '%s' (available: host)",
                 name);
    }
    return NULL;
}

static int build_feature_set(const CfPkgManifest *manifest,
                             const BuildOptions *opts, FeatureSet *out,
                             char *error, size_t error_size) {
    memset(out, 0, sizeof(*out));
    if (opts->all_features) {
        if (resolve_package_activation(manifest, NULL, 0, 0, 1,
                                       &out->activation, error,
                                       error_size) != 0)
            return -1;
    } else {
        char seed_buf[256][128];
        const char *seeds[256];
        size_t seed_count = 0;
        for (size_t a = 0; a < opts->feature_arg_count; a++) {
            const char *text = opts->feature_args[a];
            while (*text) {
                while (*text == ',' || *text == ' ' || *text == '\t') text++;
                if (!*text) break;
                const char *start = text;
                while (*text && *text != ',' && *text != ' ' && *text != '\t')
                    text++;
                size_t len = (size_t)(text - start);
                if (len >= 128) {
                    snprintf(error, error_size, "feature name is too long");
                    return -1;
                }
                if (seed_count >= 256) {
                    snprintf(error, error_size, "too many features");
                    return -1;
                }
                memcpy(seed_buf[seed_count], start, len);
                seed_buf[seed_count][len] = '\0';
                seeds[seed_count] = seed_buf[seed_count];
                seed_count++;
            }
        }
        if (resolve_package_activation(manifest, seeds, seed_count,
                                       !opts->no_default_features, 0,
                                       &out->activation, error,
                                       error_size) != 0)
            return -1;
    }
    for (size_t i = 0; i < out->activation.feature_count; i++) {
        if (out->count >= 256) {
            snprintf(error, error_size, "too many active features");
            return -1;
        }
        out->names[out->count++] = out->activation.features[i];
    }
    return 0;
}

void package_feature_query(FeatureQuery *q) {
    char error[512];
    char *dir = cfpkg_find_package_root(error, sizeof(error));
    CfPkgManifest *m = NULL;
    if (!dir || load_manifest_at(dir, &m, error, sizeof(error))) die("%s", error);
    free(dir);
    if (!m->name) die("run features inside a workspace member");
    if (q->disabled.n) die("--no-features requires toolchain = cc");
    PackageActivation active, defaults;
    if (resolve_package_activation(m, (const char *const *)q->requested.v, q->requested.n,
                                   q->use_defaults, q->all, &active, error, sizeof(error)) ||
        expand_package_activation(m, NULL, 0, 1, 0, &defaults, error, sizeof(error)))
        die("%s", error);
    for (size_t i = 0; i < active.feature_count; i++)
        push(&q->active, (char *)active.features[i]);
    for (size_t i = 0; i < defaults.feature_count; i++)
        push(&q->defaults, (char *)defaults.features[i]);

    /* The query borrows manifest strings for the lifetime of the command. */
    q->package = m->name;
    size_t cap = m->feature_count + m->dependency_count;
    q->items = calloc(cap, sizeof(*q->items));
    if (cap && !q->items) die("out of memory");
    for (size_t i = 0; i < m->feature_count; i++) {
        CfPkgFeature *f = &m->features[i];
        q->items[q->count++] = (FeatureInfo){
            .name = f->name, .description = f->description ? f->description : "",
            .category = f->category ? f->category : "",
            .enables = {f->members, f->member_count, 0},
            .requires = {f->requires, f->require_count, 0},
            .conflicts = {f->conflicts, f->conflict_count, 0},
        };
    }
    for (size_t i = 0; i < m->dependency_count; i++) {
        CfPkgDependency *d = &m->dependencies[i];
        if (d->optional && !cfpkg_manifest_find_feature(m, d->name))
            q->items[q->count++] = (FeatureInfo){
                .name = d->name, .description = "Optional dependency", .category = "dependency"};
    }
}

#define CFPKG_SCRIPT_MAX_CFGS 64

typedef struct {
    char *items[CFPKG_SCRIPT_MAX_CFGS];
    char *crates[CFPKG_SCRIPT_MAX_CFGS];
    size_t count;
} ScriptCfgList;

typedef struct {
    char *names[CFPKG_SCRIPT_MAX_CFGS];
    char *values[CFPKG_SCRIPT_MAX_CFGS];
    char *crates[CFPKG_SCRIPT_MAX_CFGS];
    size_t count;
} ScriptEnvList;

static void script_cfg_list_free(ScriptCfgList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i]);
        free(list->crates[i]);
    }
    list->count = 0;
}

static void script_env_list_free(ScriptEnvList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->names[i]);
        free(list->values[i]);
        free(list->crates[i]);
    }
    list->count = 0;
}

static int script_env_add(ScriptEnvList *list, const char *name, size_t name_len,
                          const char *value, const char *crate,
                          char *error, size_t error_size) {
    if (!name_len || name_len >= 128) {
        snprintf(error, error_size, "invalid rustc-env variable name");
        return -1;
    }
    for (size_t i = 0; i < name_len; i++) {
        unsigned char c = (unsigned char)name[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 c == '_' || (i > 0 && c >= '0' && c <= '9');
        if (!ok) {
            snprintf(error, error_size,
                     "invalid rustc-env variable name '%.*s'", (int)name_len,
                     name);
            return -1;
        }
    }
    if (!crate) crate = "";
    for (size_t i = 0; i < list->count; i++) {
        if (strlen(list->names[i]) == name_len &&
            !memcmp(list->names[i], name, name_len) &&
            !strcmp(list->crates[i], crate)) {
            char *copy = dup_text(value, strlen(value));
            if (!copy) {
                snprintf(error, error_size, "out of memory");
                return -1;
            }
            free(list->values[i]);
            list->values[i] = copy;
            return 0;
        }
    }
    if (list->count >= CFPKG_SCRIPT_MAX_CFGS) {
        snprintf(error, error_size, "too many build script rustc-env values");
        return -1;
    }
    char *name_copy = dup_text(name, name_len);
    char *value_copy = dup_text(value, strlen(value));
    char *crate_copy = dup_text(crate, strlen(crate));
    if (!name_copy || !value_copy || !crate_copy) {
        free(name_copy);
        free(value_copy);
        free(crate_copy);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    list->crates[list->count] = crate_copy;
    list->names[list->count] = name_copy;
    list->values[list->count] = value_copy;
    list->count++;
    return 0;
}

static int script_cfg_add_owner(ScriptCfgList *list, const char *value,
                                const char *owner, char *error,
                                size_t error_size) {
    while (*value == ' ' || *value == '\t') value++;
    size_t len = strlen(value);
    while (len > 0 && (value[len - 1] == ' ' || value[len - 1] == '\t'))
        len--;
    if (!len) return 0;
    if (!owner) owner = "";
    for (size_t i = 0; i < list->count; i++) {
        if (strlen(list->items[i]) == len &&
            !memcmp(list->items[i], value, len) &&
            list->crates[i] && !strcmp(list->crates[i], owner))
            return 0;
    }
    if (list->count >= CFPKG_SCRIPT_MAX_CFGS) {
        snprintf(error, error_size, "too many build script cfg values");
        return -1;
    }
    char *copy = dup_text(value, len);
    char *owner_copy = dup_text(owner, strlen(owner));
    if (!copy || !owner_copy) {
        free(copy);
        free(owner_copy);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    list->items[list->count] = copy;
    list->crates[list->count] = owner_copy;
    list->count++;
    return 0;
}

#ifdef _WIN32
extern char ***__p__environ(void);
#define CFPKG_ENVIRON (*__p__environ())
#else
extern char **environ;
#define CFPKG_ENVIRON environ
#endif

static void clear_cargo_feature_env(void) {
    for (;;) {
        char key[256];
        int found = 0;
        for (char **entry = CFPKG_ENVIRON; entry && *entry; entry++) {
            if (!strncmp(*entry, "CARGO_FEATURE_", 14)) {
                const char *eq = strchr(*entry, '=');
                size_t len = eq ? (size_t)(eq - *entry) : strlen(*entry);
                if (len >= sizeof(key)) len = sizeof(key) - 1;
                memcpy(key, *entry, len);
                key[len] = '\0';
                unsetenv(key);
                found = 1;
                break;
            }
        }
        if (!found) break;
    }
}

typedef struct {
    char *key;
    char *value; /* NULL when previously unset */
} SavedEnvVar;

typedef struct {
    SavedEnvVar *items;
    size_t count;
    size_t cap;
} SavedEnvList;

static void saved_env_free(SavedEnvList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].key);
        free(list->items[i].value);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

static int saved_env_push(SavedEnvList *list, const char *key,
                          const char *value) {
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 16;
        SavedEnvVar *grown = (SavedEnvVar *)realloc(
            list->items, cap * sizeof(*grown));
        if (!grown) return -1;
        list->items = grown;
        list->cap = cap;
    }
    char *key_copy = dup_text(key, strlen(key));
    char *val_copy = value ? dup_text(value, strlen(value)) : NULL;
    if (!key_copy || (value && !val_copy)) {
        free(key_copy);
        free(val_copy);
        return -1;
    }
    list->items[list->count].key = key_copy;
    list->items[list->count].value = val_copy;
    list->count++;
    return 0;
}

static int save_build_script_env(SavedEnvList *saved) {
    static const char *const fixed_keys[] = {
        "OUT_DIR",
        "CFABRIC_AS_RUSTC",
        "CARGO_MANIFEST_DIR",
        "RUSTC",
        "CARGO_PKG_NAME",
        "CARGO_PKG_VERSION",
        "CARGO_PKG_VERSION_MAJOR",
        "CARGO_PKG_VERSION_MINOR",
        "CARGO_PKG_VERSION_PATCH",
        "CARGO_PKG_VERSION_PRE",
        "CARGO_PKG_VERSION_BUILD",
        "CARGO_CFG_TARGET_OS",
        "CARGO_CFG_TARGET_ARCH",
        "CARGO_CFG_TARGET_FAMILY",
        "CARGO_CFG_TARGET_ENV",
        "CARGO_CFG_TARGET_VENDOR",
        "CARGO_CFG_TARGET_POINTER_WIDTH",
        "CARGO_CFG_TARGET_ENDIAN",
        "PROFILE",
        "DEBUG",
        "OPT_LEVEL",
        "TARGET",
        "HOST",
    };
    memset(saved, 0, sizeof(*saved));
    for (size_t i = 0; i < sizeof(fixed_keys) / sizeof(fixed_keys[0]); i++) {
        if (saved_env_push(saved, fixed_keys[i], getenv(fixed_keys[i])) != 0) {
            saved_env_free(saved);
            return -1;
        }
    }
    for (char **entry = CFPKG_ENVIRON; entry && *entry; entry++) {
        if (!strncmp(*entry, "CARGO_FEATURE_", 14)) {
            const char *eq = strchr(*entry, '=');
            if (!eq) continue;
            size_t len = (size_t)(eq - *entry);
            char *key = (char *)malloc(len + 1);
            if (!key) {
                saved_env_free(saved);
                return -1;
            }
            memcpy(key, *entry, len);
            key[len] = '\0';
            int rc = saved_env_push(saved, key, eq + 1);
            free(key);
            if (rc != 0) {
                saved_env_free(saved);
                return -1;
            }
        }
    }
    return 0;
}

static void restore_build_script_env(SavedEnvList *saved) {
    clear_cargo_feature_env();
    for (size_t i = saved->count; i-- > 0;) {
        if (saved->items[i].value)
            setenv(saved->items[i].key, saved->items[i].value, 1);
        else
            unsetenv(saved->items[i].key);
    }
    saved_env_free(saved);
}

static void set_build_script_env(const CfPkgPackageNode *node,
                                 const CfPkgProfile *profile,
                                 const CfPkgTarget *target,
                                 const char *out_dir,
                                 const char *rustc_path) {
    (void)target;
    setenv("OUT_DIR", out_dir, 1);
    setenv("CFABRIC_AS_RUSTC", "1", 1);
    setenv("CARGO_MANIFEST_DIR", node->root, 1);
    if (rustc_path && rustc_path[0]) setenv("RUSTC", rustc_path, 1);
    else unsetenv("RUSTC");
    setenv("CARGO_PKG_NAME", node->manifest->name, 1);
    setenv("CARGO_PKG_VERSION", node->manifest->version, 1);
    {
        const char *ver = node->manifest->version ? node->manifest->version : "";
        const char *p1 = strchr(ver, '.');
        const char *p2 = p1 ? strchr(p1 + 1, '.') : NULL;
        const char *pre = strchr(ver, '-');
        char major[32] = "", minor[32] = "", patch[32] = "", prebuf[64] = "";
        if (p1) {
            size_t n = (size_t)(p1 - ver);
            if (n >= sizeof(major)) n = sizeof(major) - 1;
            memcpy(major, ver, n);
            major[n] = 0;
            const char *end = pre ? pre : (p2 ? p2 : ver + strlen(ver));
            n = (size_t)(end - (p1 + 1));
            if (n >= sizeof(minor)) n = sizeof(minor) - 1;
            memcpy(minor, p1 + 1, n);
            minor[n] = 0;
            if (p2) {
                end = pre ? pre : ver + strlen(ver);
                n = (size_t)(end - (p2 + 1));
                if (n >= sizeof(patch)) n = sizeof(patch) - 1;
                memcpy(patch, p2 + 1, n);
                patch[n] = 0;
            }
            if (pre) {
                const char *plus = strchr(pre + 1, '+');
                size_t npre = plus ? (size_t)(plus - (pre + 1))
                                   : strlen(pre + 1);
                if (npre >= sizeof(prebuf)) npre = sizeof(prebuf) - 1;
                memcpy(prebuf, pre + 1, npre);
                prebuf[npre] = 0;
            }
        }
        setenv("CARGO_PKG_VERSION_MAJOR", major, 1);
        setenv("CARGO_PKG_VERSION_MINOR", minor, 1);
        setenv("CARGO_PKG_VERSION_PATCH", patch, 1);
        setenv("CARGO_PKG_VERSION_PRE", prebuf, 1);
        setenv("CARGO_PKG_VERSION_BUILD", "", 1);
    }
    setenv("PROFILE", profile->name, 1);
    setenv("DEBUG", profile->debug ? "true" : "false", 1);
    setenv("OPT_LEVEL", profile->debug ? "0" : "2", 1);
    {
#if defined(_WIN32)
        const char *host_os = "windows", *host_arch = "x86_64",
                   *host_family = "windows", *host_env = "msvc",
                   *host_vendor = "pc", *host_endian = "little";
#elif defined(__APPLE__)
#if defined(__aarch64__)
        const char *host_arch = "aarch64";
#else
        const char *host_arch = "x86_64";
#endif
        const char *host_os = "macos", *host_family = "unix",
                   *host_env = "", *host_vendor = "apple",
                   *host_endian = "little";
#elif defined(__aarch64__)
        const char *host_os = "linux", *host_arch = "aarch64",
                   *host_family = "unix", *host_env = "gnu",
                   *host_vendor = "unknown", *host_endian = "little";
#else
        const char *host_os = "linux", *host_arch = "x86_64",
                   *host_family = "unix", *host_env = "gnu",
                   *host_vendor = "unknown", *host_endian = "little";
#endif
        setenv("CARGO_CFG_TARGET_OS", host_os, 1);
        setenv("CARGO_CFG_TARGET_ARCH", host_arch, 1);
        setenv("CARGO_CFG_TARGET_FAMILY", host_family, 1);
        setenv("CARGO_CFG_TARGET_ENV", host_env, 1);
        setenv("CARGO_CFG_TARGET_VENDOR", host_vendor, 1);
        setenv("CARGO_CFG_TARGET_POINTER_WIDTH",
               sizeof(void *) == 8 ? "64" : "32", 1);
        setenv("CARGO_CFG_TARGET_ENDIAN", host_endian, 1);
        char triple[160];
#if defined(_WIN32)
        snprintf(triple, sizeof(triple), "%s-pc-windows-msvc", host_arch);
#elif defined(__APPLE__)
        snprintf(triple, sizeof(triple), "%s-apple-darwin", host_arch);
#else
        snprintf(triple, sizeof(triple), "%s-%s-linux-%s", host_arch,
                 host_vendor, host_env);
#endif
        setenv("TARGET", triple, 1);
        setenv("HOST", triple, 1);
    }
    clear_cargo_feature_env();
    for (size_t i = 0; i < node->feature_count; i++) {
        const char *feature = node->features[i];
        char name[256];
        size_t out = 0;
        const char prefix[] = "CARGO_FEATURE_";
        memcpy(name, prefix, sizeof(prefix) - 1);
        out = sizeof(prefix) - 1;
        for (const char *p = feature; *p && out + 1 < sizeof(name); p++) {
            unsigned char c = (unsigned char)*p;
            if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
            else if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
                c = '_';
            name[out++] = (char)c;
        }
        name[out] = '\0';
        setenv(name, "1", 1);
    }
}

typedef struct {
    char hash[65];
    char *path;
} ScriptWatch;

typedef struct {
    char hash[65];
    char *name;
} ScriptEnvWatch;

typedef struct {
    char compile_fp[65];
    char manifest_fp[65];
    char package_fp[65];
    int has_package_fp;
    char **cfgs;
    size_t cfg_count;
    size_t cfg_cap;
    ScriptWatch *watches;
    size_t watch_count;
    size_t watch_cap;
    ScriptEnvWatch *envs;
    size_t env_count;
    size_t env_cap;
    char **rustc_env_names;
    char **rustc_env_values;
    size_t rustc_env_count;
    size_t rustc_env_cap;
} BuildScriptState;

static void build_state_free(BuildScriptState *st) {
    for (size_t i = 0; i < st->cfg_count; i++) free(st->cfgs[i]);
    free(st->cfgs);
    for (size_t i = 0; i < st->watch_count; i++) free(st->watches[i].path);
    free(st->watches);
    for (size_t i = 0; i < st->env_count; i++) free(st->envs[i].name);
    free(st->envs);
    for (size_t i = 0; i < st->rustc_env_count; i++) {
        free(st->rustc_env_names[i]);
        free(st->rustc_env_values[i]);
    }
    free(st->rustc_env_names);
    free(st->rustc_env_values);
    memset(st, 0, sizeof(*st));
}

static int build_state_add_cfg(BuildScriptState *st, const char *cfg) {
    if (st->cfg_count == st->cfg_cap) {
        size_t cap = st->cfg_cap ? st->cfg_cap * 2 : 8;
        char **grown = (char **)realloc(st->cfgs, cap * sizeof(*grown));
        if (!grown) return -1;
        st->cfgs = grown;
        st->cfg_cap = cap;
    }
    char *copy = dup_text(cfg, strlen(cfg));
    if (!copy) return -1;
    st->cfgs[st->cfg_count++] = copy;
    return 0;
}

static int build_state_add_watch(BuildScriptState *st, const char *hash,
                                 const char *path) {
    if (st->watch_count == st->watch_cap) {
        size_t cap = st->watch_cap ? st->watch_cap * 2 : 8;
        ScriptWatch *grown =
            (ScriptWatch *)realloc(st->watches, cap * sizeof(*grown));
        if (!grown) return -1;
        st->watches = grown;
        st->watch_cap = cap;
    }
    char *copy = dup_text(path, strlen(path));
    if (!copy) return -1;
    ScriptWatch *w = &st->watches[st->watch_count++];
    snprintf(w->hash, sizeof(w->hash), "%s", hash);
    w->path = copy;
    return 0;
}

static int build_state_add_env(BuildScriptState *st, const char *hash,
                               const char *name) {
    if (st->env_count == st->env_cap) {
        size_t cap = st->env_cap ? st->env_cap * 2 : 8;
        ScriptEnvWatch *grown =
            (ScriptEnvWatch *)realloc(st->envs, cap * sizeof(*grown));
        if (!grown) return -1;
        st->envs = grown;
        st->env_cap = cap;
    }
    char *copy = dup_text(name, strlen(name));
    if (!copy) return -1;
    ScriptEnvWatch *e = &st->envs[st->env_count++];
    snprintf(e->hash, sizeof(e->hash), "%s", hash);
    e->name = copy;
    return 0;
}

static int build_state_add_rustc_env(BuildScriptState *st, const char *name,
                                      const char *value) {
    for (size_t i = 0; i < st->rustc_env_count; i++) {
        if (!strcmp(st->rustc_env_names[i], name)) {
            char *copy = dup_text(value, strlen(value));
            if (!copy) return -1;
            free(st->rustc_env_values[i]);
            st->rustc_env_values[i] = copy;
            return 0;
        }
    }
    if (st->rustc_env_count == st->rustc_env_cap) {
        size_t cap = st->rustc_env_cap ? st->rustc_env_cap * 2 : 8;
        char **names = (char **)realloc(st->rustc_env_names,
                                        cap * sizeof(*names));
        if (!names) return -1;
        st->rustc_env_names = names;
        char **values = (char **)realloc(st->rustc_env_values,
                                         cap * sizeof(*values));
        if (!values) return -1;
        st->rustc_env_values = values;
        st->rustc_env_cap = cap;
    }
    char *name_copy = dup_text(name, strlen(name));
    char *value_copy = dup_text(value, strlen(value));
    if (!name_copy || !value_copy) {
        free(name_copy);
        free(value_copy);
        return -1;
    }
    st->rustc_env_names[st->rustc_env_count] = name_copy;
    st->rustc_env_values[st->rustc_env_count] = value_copy;
    st->rustc_env_count++;
    return 0;
}

static int build_state_load(const char *path, BuildScriptState *st) {
    memset(st, 0, sizeof(*st));
    char error[128];
    char *data = NULL;
    size_t length = 0;
    if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0)
        return -1;
    int header = 0;
    char *cursor = data;
    int ok = 1;
    while (cursor && *cursor && ok) {
        char *line = cursor;
        char *nl = strchr(cursor, '\n');
        if (nl) {
            *nl = '\0';
            cursor = nl + 1;
        } else {
            cursor = NULL;
        }
        size_t len = strlen(line);
        while (len > 0 && line[len - 1] == '\r') line[--len] = '\0';
        if (!header) {
            if (strcmp(line, "CFPKG_BUILD_STATE 2") != 0) {
                ok = 0;
                break;
            }
            header = 1;
            continue;
        }
        if (!strncmp(line, "compile ", 8) && strlen(line + 8) == 64) {
            memcpy(st->compile_fp, line + 8, 64);
            st->compile_fp[64] = '\0';
        } else if (!strncmp(line, "manifest ", 9) && strlen(line + 9) == 64) {
            memcpy(st->manifest_fp, line + 9, 64);
            st->manifest_fp[64] = '\0';
        } else if (!strncmp(line, "package ", 8) && strlen(line + 8) == 64) {
            memcpy(st->package_fp, line + 8, 64);
            st->package_fp[64] = '\0';
            st->has_package_fp = 1;
        } else if (!strncmp(line, "cfg ", 4)) {
            if (line[4] && build_state_add_cfg(st, line + 4) != 0) ok = 0;
        } else if (!strncmp(line, "watch ", 6)) {
            const char *rest = line + 6;
            const char *sp = strchr(rest, ' ');
            if (!sp || sp == rest || sp - rest > 64 || !sp[1]) {
                ok = 0;
            } else {
                char hash[65];
                size_t hlen = (size_t)(sp - rest);
                memcpy(hash, rest, hlen);
                hash[hlen] = '\0';
                if (build_state_add_watch(st, hash, sp + 1) != 0) ok = 0;
            }
        } else if (!strncmp(line, "env ", 4)) {
            const char *rest = line + 4;
            const char *sp = strchr(rest, ' ');
            if (!sp || sp == rest || sp - rest > 64 || !sp[1]) {
                ok = 0;
            } else {
                char hash[65];
                size_t hlen = (size_t)(sp - rest);
                memcpy(hash, rest, hlen);
                hash[hlen] = '\0';
                if (build_state_add_env(st, hash, sp + 1) != 0) ok = 0;
            }
        } else if (!strncmp(line, "rustc-env ", 10)) {
            const char *rest = line + 10;
            const char *sp = strchr(rest, ' ');
            if (!sp || sp == rest) {
                ok = 0;
            } else {
                char name[128];
                size_t nlen = (size_t)(sp - rest);
                if (nlen >= sizeof(name)) {
                    ok = 0;
                } else {
                    memcpy(name, rest, nlen);
                    name[nlen] = '\0';
                    if (build_state_add_rustc_env(st, name, sp + 1) != 0)
                        ok = 0;
                }
            }
        } else if (line[0]) {
            ok = 0;
        }
    }
    free(data);
    if (!header || !ok || !st->compile_fp[0] || !st->manifest_fp[0]) {
        build_state_free(st);
        return -1;
    }
    return 0;
}

static int build_state_save(const char *path, const BuildScriptState *st) {
    CmdText text;
    memset(&text, 0, sizeof(text));
    if (cmd_text_append(&text, "CFPKG_BUILD_STATE 2\ncompile %s\nmanifest %s\n",
                       st->compile_fp, st->manifest_fp) != 0)
        goto oom;
    if (st->has_package_fp &&
        cmd_text_append(&text, "package %s\n", st->package_fp) != 0)
        goto oom;
    for (size_t i = 0; i < st->cfg_count; i++) {
        if (cmd_text_append(&text, "cfg %s\n", st->cfgs[i]) != 0) goto oom;
    }
    for (size_t i = 0; i < st->watch_count; i++) {
        if (cmd_text_append(&text, "watch %s %s\n", st->watches[i].hash,
                           st->watches[i].path) != 0)
            goto oom;
    }
    for (size_t i = 0; i < st->env_count; i++) {
        if (cmd_text_append(&text, "env %s %s\n", st->envs[i].hash,
                           st->envs[i].name) != 0)
            goto oom;
    }
    for (size_t i = 0; i < st->rustc_env_count; i++) {
        if (cmd_text_append(&text, "rustc-env %s %s\n",
                           st->rustc_env_names[i],
                           st->rustc_env_values[i]) != 0)
            goto oom;
    }
    char error[256];
    if (cfpkg_write_file(path, text.data ? text.data : "", text.length,
                         error, sizeof(error)) != 0) {
        fprintf(stderr, "cfpkg: warning: cannot write build script cache: %s\n",
                error);
    }
    free(text.data);
    return 0;
oom:
    free(text.data);
    return -1;
}

static int hash_file_hex(const char *path, char out[65], char *error,
                         size_t error_size) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    if (sha_hash_file(&ctx, path, error, error_size) != 0) return -1;
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
    return 0;
}

static int hash_path_value(const char *path, char out[65], char *error,
                           size_t error_size) {
    struct stat st;
    if (stat(path, &st) != 0) {
        strcpy(out, "missing");
        return 0;
    }
    if (S_ISDIR(st.st_mode))
        return package_tree_checksum(path, out, error, error_size);
    if (S_ISREG(st.st_mode))
        return hash_file_hex(path, out, error, error_size);
    strcpy(out, "missing");
    return 0;
}

static void env_value_hash(const char *name, char out[65]) {
    const char *value = getenv(name);
    if (!value) {
        strcpy(out, "unset");
        return;
    }
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    sha_update_text(&ctx, value);
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
}

static void build_script_cache_key(const char *root, char key[17]) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    sha_update_text(&ctx, "pkg");
    sha_update_text(&ctx, root);
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    char hex[65];
    cfpkg_sha256_hex(digest, hex);
    memcpy(key, hex, 16);
    key[16] = '\0';
}

static int build_script_cache_path(char *path, size_t size,
                                   const char *target_dir, const char *root,
                                   const char *name) {
    char key[17];
    build_script_cache_key(root, key);
    int n = snprintf(path, size, "%s/cfg/build/%s/%s", target_dir, key, name);
    return n >= 0 && (size_t)n < size ? 0 : -1;
}

static int path_in_dir(const char *path, const char *dir) {
    size_t len = strlen(dir);
    return !strncmp(path, dir, len) && (!path[len] || path[len] == '/');
}


/* ------------------------------------------------------------------ */
/* Cache helpers: resolved graphs and per-crate Rust check results     */
/* ------------------------------------------------------------------ */

static int cfpkg_cache_disabled(void) {
    const char *v = getenv("CFPKG_NO_CACHE");
    return v && *v && strcmp(v, "0") != 0;
}

static char *cfpkg_cache_path(const char *subdir, const char *key,
                              char *error, size_t error_size) {
    const char *home = getenv("CFPKG_HOME");
    char *alloc_home = NULL;
    if (!home || !*home) {
        const char *user_home = getenv("HOME");
        if (!user_home || !*user_home) {
            snprintf(error, error_size, "cannot locate CFPKG_HOME or HOME");
            return NULL;
        }
        alloc_home = join_path(user_home, ".cache/cfpkg");
        if (!alloc_home) {
            snprintf(error, error_size, "out of memory");
            return NULL;
        }
        home = alloc_home;
    }
    char *cache_root = join_path(home, "cache");
    char *dir = cache_root ? join_path(cache_root, subdir) : NULL;
    char *file = dir ? join_path(dir, key) : NULL;
    if (!file) {
        free(alloc_home);
        free(cache_root);
        free(dir);
        snprintf(error, error_size, "out of memory");
        return NULL;
    }
    if (cfpkg_mkdir_p(dir, error, error_size) != 0) {
        free(alloc_home);
        free(cache_root);
        free(dir);
        free(file);
        return NULL;
    }
    free(alloc_home);
    free(cache_root);
    free(dir);
    return file;
}

/* Content digest of the cfabric executable.  Hashing the ~17MB binary on
 * every cfpkg invocation dominated warm no-op time, so cache the digest keyed
 * by the executable's absolute path and stat fingerprint (dev/inode/size/
 * mtime/ctime).  Any rebuild changes the fingerprint and forces a rehash. */
static int cfabric_content_id(const char *path, char out[65], char *error,
                               size_t error_size) {
    struct stat st;
    if (stat(path, &st) != 0) {
        snprintf(error, error_size, "cannot read '%s': %s", path,
                 strerror(errno));
        return -1;
    }
    char fp[192];
    format_stat_fingerprint(&st, fp, sizeof(fp));
    char *cache_path = NULL;
    if (!cfpkg_cache_disabled()) {
        CfPkgSha256 kctx;
        cfpkg_sha256_init(&kctx);
        sha_update_text(&kctx, path);
        unsigned char kdigest[32];
        cfpkg_sha256_final(&kctx, kdigest);
        char key[65];
        cfpkg_sha256_hex(kdigest, key);
        char cerr[160];
        cache_path = cfpkg_cache_path("cfabric-id", key, cerr, sizeof(cerr));
        if (cache_path) {
            char *data = NULL;
            size_t length = 0;
            char rerr[160];
            if (cfpkg_read_file(cache_path, &data, &length, rerr,
                                 sizeof(rerr)) == 0) {
                /* "<stat-fingerprint> <sha256-hex>\n" */
                size_t fplen = strlen(fp);
                if (data && length == fplen + 1 + 64 + 1 &&
                    memcmp(data, fp, fplen) == 0 && data[fplen] == ' ') {
                    memcpy(out, data + fplen + 1, 64);
                    out[64] = '\0';
                    int hex_ok = 1;
                    for (int i = 0; i < 64; i++)
                        if (!((out[i] >= '0' && out[i] <= '9') ||
                              (out[i] >= 'a' && out[i] <= 'f')))
                            hex_ok = 0;
                    free(data);
                    if (hex_ok) {
                        free(cache_path);
                        return 0;
                    }
                } else {
                    free(data);
                }
            }
        }
    }
    if (hash_file_hex(path, out, error, error_size) != 0) {
        free(cache_path);
        return -1;
    }
    if (cache_path) {
        char line[512];
        int n = snprintf(line, sizeof(line), "%s %s\n", fp, out);
        char werr[160];
        if (n > 0)
            (void)cfpkg_write_file_atomic(cache_path, line, (size_t)n, werr,
                                           sizeof(werr));
        free(cache_path);
    }
    return 0;
}

static void cache_hash_kv(CfPkgSha256 *ctx, const char *key, const char *value) {
    sha_update_text(ctx, key);
    sha_update_text(ctx, value ? value : "");
}

static void cache_hash_file_or_text(CfPkgSha256 *ctx, const char *key,
                                    const char *path, char *error,
                                    size_t error_size) {
    char digest[65];
    if (hash_file_hex(path, digest, error, error_size) == 0) {
        cache_hash_kv(ctx, key, digest);
    } else {
        cache_hash_kv(ctx, key, "missing");
        if (error && error_size) error[0] = '\0';
    }
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static int compute_target_graph_cache_key(const LoadedPackage *pkg,
                                          const BuildSpec *spec,
                                          int include_dev,
                                          const FeatureSet *features,
                                          char out[65], char *error,
                                          size_t error_size) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cache_hash_kv(&ctx, "format", "cfpkg-graph-v1");
    cache_hash_kv(&ctx, "cfpkg", CFPKG_VERSION);
    cache_hash_kv(&ctx, "root", pkg->root);
    cache_hash_kv(&ctx, "workspace", pkg->workspace_root ? pkg->workspace_root : "");
    cache_hash_kv(&ctx, "kind", spec->is_lib ? "lib" : "bin");
    cache_hash_kv(&ctx, "name", spec->name ? spec->name : "");
    cache_hash_kv(&ctx, "path", spec->path ? spec->path : "");
    cache_hash_kv(&ctx, "include_dev", include_dev ? "1" : "0");
    for (size_t i = 0; i < features->activation.feature_count; i++)
        cache_hash_kv(&ctx, "feature", features->activation.features[i]);
    for (size_t i = 0; i < features->activation.active_optional_count; i++)
        cache_hash_kv(&ctx, "opt", features->activation.active_optional[i]);
    for (size_t i = 0; i < features->activation.dep_feature_spec_count; i++)
        cache_hash_kv(&ctx, "spec", features->activation.dep_feature_specs[i]);
    char *manifest = package_manifest_path(pkg->root);
    if (!manifest) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    cache_hash_file_or_text(&ctx, "manifest", manifest, error, error_size);
    free(manifest);
    if (pkg->workspace_root) {
        char *ws_manifest = package_manifest_path(pkg->workspace_root);
        if (!ws_manifest) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        cache_hash_file_or_text(&ctx, "ws_manifest", ws_manifest, error,
                                error_size);
        free(ws_manifest);
    }
    char *lock = join_path(pkg->target_base, "cfpkg.lock");
    if (!lock) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    cache_hash_file_or_text(&ctx, "lockfile", lock, error, error_size);
    free(lock);
    const char *cargo_home = getenv("CARGO_HOME");
    cache_hash_kv(&ctx, "cargo_home", cargo_home ? cargo_home : "");
    const char *use_cargo = getenv("CFPKG_USE_CARGO_CACHE");
    cache_hash_kv(&ctx, "use_cargo", use_cargo ? use_cargo : "");
    const char *offline = getenv("CFPKG_OFFLINE");
    cache_hash_kv(&ctx, "offline", offline ? offline : "");
    const char *index_url = getenv("CFPKG_INDEX_URL");
    cache_hash_kv(&ctx, "index_url", index_url ? index_url : "");
    const char *crates_url = getenv("CFPKG_CRATES_URL");
    cache_hash_kv(&ctx, "crates_url", crates_url ? crates_url : "");
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
    return 0;
}

static void cache_text_escaped(CmdText *buf, const char *text) {
    if (!text) {
        cmd_text_append(buf, "-\n");
        return;
    }
    cmd_text_append(buf, "+");
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' ||
            *p == '.' || *p == '/' || *p == ':' || *p == '@' || *p == '+' ||
            *p == '~' || *p == '=') {
            cmd_text_append(buf, "%c", *p);
        } else {
            cmd_text_append(buf, "%%%02X", *p);
        }
    }
    cmd_text_append(buf, "\n");
}

typedef struct {
    const char *p;
    const char *end;
    int failed;
} CacheReader;

static char *cache_read_line_raw(CacheReader *r, size_t *len) {
    if (r->failed || r->p >= r->end) {
        r->failed = 1;
        return NULL;
    }
    const char *start = r->p;
    const char *nl = memchr(start, '\n', (size_t)(r->end - start));
    const char *end = nl ? nl : r->end;
    size_t n = (size_t)(end - start);
    if (n && start[n - 1] == '\r') n--;
    char *line = dup_text(start, n);
    if (!line) {
        r->failed = 1;
        return NULL;
    }
    if (nl) r->p = nl + 1;
    else r->p = r->end;
    if (len) *len = n;
    return line;
}

static int cache_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *cache_read_text_value(CacheReader *r, int *is_null) {
    size_t n = 0;
    char *line = cache_read_line_raw(r, &n);
    if (!line) {
        if (is_null) *is_null = 1;
        return NULL;
    }
    if (n == 1 && line[0] == '-') {
        free(line);
        if (is_null) *is_null = 1;
        return NULL;
    }
    if (n < 1 || line[0] != '+') {
        free(line);
        r->failed = 1;
        if (is_null) *is_null = 1;
        return NULL;
    }
    char *out = (char *)malloc(n);
    if (!out) {
        free(line);
        r->failed = 1;
        if (is_null) *is_null = 1;
        return NULL;
    }
    size_t used = 0;
    for (size_t i = 1; i < n; i++) {
        unsigned char c = (unsigned char)line[i];
        if (c == '%') {
            if (i + 2 >= n) {
                free(line);
                free(out);
                r->failed = 1;
                if (is_null) *is_null = 1;
                return NULL;
            }
            int hi = cache_hex_digit(line[i + 1]);
            int lo = cache_hex_digit(line[i + 2]);
            if (hi < 0 || lo < 0) {
                free(line);
                free(out);
                r->failed = 1;
                if (is_null) *is_null = 1;
                return NULL;
            }
            out[used++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            out[used++] = (char)c;
        }
    }
    out[used] = '\0';
    free(line);
    if (is_null) *is_null = 0;
    return out;
}

static int cache_read_size(CacheReader *r, size_t *out) {
    size_t n = 0;
    char *line = cache_read_line_raw(r, &n);
    if (!line) return -1;
    char *endp = NULL;
    errno = 0;
    unsigned long long value = strtoull(line, &endp, 10);
    int ok = errno == 0 && endp && *endp == '\0';
    free(line);
    if (!ok) {
        r->failed = 1;
        return -1;
    }
    *out = (size_t)value;
    return 0;
}

static int cache_read_expect(CacheReader *r, const char *expected) {
    size_t n = 0;
    char *line = cache_read_line_raw(r, &n);
    if (!line) return -1;
    int ok = strcmp(line, expected) == 0;
    free(line);
    if (!ok) r->failed = 1;
    return ok ? 0 : -1;
}

static int save_graph_cache(const char *path, const CfPkgPackageGraph *graph,
                            char *error, size_t error_size) {
    CmdText buf;
    memset(&buf, 0, sizeof(buf));
    if (cmd_text_append(&buf, "CFPKG_GRAPH_CACHE 3\n") != 0 ||
        cmd_text_append(&buf, "%s\n", CFPKG_VERSION) != 0) {
        free(buf.data);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    cmd_text_append(&buf, "%zu\n", graph->root_index);
    cmd_text_append(&buf, "%zu\n", graph->node_count);
    cmd_text_append(&buf, "%zu\n", graph->proc_macro_count);
    for (size_t i = 0; i < graph->proc_macro_count; i++)
        cache_text_escaped(&buf, graph->proc_macro_names[i]);
    for (size_t i = 0; i < graph->node_count && !buf.failed; i++) {
        const CfPkgPackageNode *n = &graph->nodes[i];
        cmd_text_append(&buf, "node\n");
        cache_text_escaped(&buf, n->crate_name);
        cmd_text_append(&buf, "%zu\n", n->import_len);
        cache_text_escaped(&buf, n->package_name);
        cache_text_escaped(&buf, n->version);
        cache_text_escaped(&buf, n->language);
        cache_text_escaped(&buf, n->root);
        cache_text_escaped(&buf, n->source_path);
        cache_text_escaped(&buf, n->source_kind);
        cache_text_escaped(&buf, n->source_git);
        cache_text_escaped(&buf, n->source_rev);
        cmd_text_append(&buf, "%d\n", n->is_lib ? 1 : 0);
        cmd_text_append(&buf, "%zu\n", n->feature_count);
        for (size_t f = 0; f < n->feature_count; f++)
            cache_text_escaped(&buf, n->features[f]);
        cmd_text_append(&buf, "%zu\n", n->dep_count);
        for (size_t d = 0; d < n->dep_count; d++)
            cache_text_escaped(&buf, n->dep_names[d]);
        for (size_t d = 0; d < n->dep_count; d++)
            cache_text_escaped(&buf, n->dep_package_names
                                          ? n->dep_package_names[d] : NULL);
        const CfPkgManifest *m = n->manifest;
        cache_text_escaped(&buf, m ? m->name : NULL);
        cache_text_escaped(&buf, m ? m->version : NULL);
        cache_text_escaped(&buf, m ? m->language : NULL);
        cmd_text_append(&buf, "%d\n", m && m->build_disabled ? 1 : 0);
        cache_text_escaped(&buf, m ? m->build_script_path : NULL);
    }
    if (buf.failed) {
        free(buf.data);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int status = cfpkg_write_file_atomic(path, buf.data ? buf.data : "",
                                         buf.length, error, error_size);
    free(buf.data);
    return status;
}

static CfPkgManifest *cache_minimal_manifest(char *name, char *version,
                                             char *language,
                                             char *build_script_path,
                                             int build_disabled) {
    CfPkgManifest *m = (CfPkgManifest *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->name = name;
    m->version = version;
    m->language = language;
    m->build_script_path = build_script_path;
    m->build_disabled = build_disabled;
    return m;
}

static int load_graph_cache(const char *path, GraphStorage *gs,
                            CfPkgPackageGraph *out, char *error,
                            size_t error_size) {
    char *data = NULL;
    size_t length = 0;
    char local_error[256];
    if (cfpkg_read_file(path, &data, &length, local_error,
                        sizeof(local_error)) != 0)
        return 0;
    CacheReader r;
    r.p = data;
    r.end = data + length;
    r.failed = 0;
    char *hdr = cache_read_line_raw(&r, NULL);
    if (!hdr || strcmp(hdr, "CFPKG_GRAPH_CACHE 3") != 0) {
        free(hdr);
        free(data);
        return 0;
    }
    free(hdr);
    char *ver = cache_read_line_raw(&r, NULL);
    if (!ver || strcmp(ver, CFPKG_VERSION) != 0) {
        free(ver);
        free(data);
        return 0;
    }
    free(ver);
    size_t root_index = 0, node_count = 0, proc_macro_count = 0;
    if (cache_read_size(&r, &root_index) != 0 ||
        cache_read_size(&r, &node_count) != 0 ||
        cache_read_size(&r, &proc_macro_count) != 0 ||
        root_index >= node_count || node_count > 4096 ||
        proc_macro_count > 1024) {
        free(data);
        return 0;
    }
    char **proc_macro_names = NULL;
    if (proc_macro_count) {
        proc_macro_names = (char **)calloc(proc_macro_count,
                                           sizeof(*proc_macro_names));
        if (!proc_macro_names) { free(data); return 0; }
        for (size_t i = 0; i < proc_macro_count; i++) {
            proc_macro_names[i] = cache_read_text_value(&r, NULL);
            if (r.failed || !proc_macro_names[i]) {
                for (size_t j = 0; j < i; j++) free(proc_macro_names[j]);
                free(proc_macro_names);
                free(data);
                return 0;
            }
        }
    }
    CfPkgPackageNode *nodes = (CfPkgPackageNode *)calloc(node_count,
                                                         sizeof(*nodes));
    unsigned char *states = (unsigned char *)calloc(node_count, 1);
    CfPkgManifest **owned = (CfPkgManifest **)calloc(node_count,
                                                     sizeof(*owned));
    if (!nodes || !states || !owned) {
        free(nodes);
        free(states);
        free(owned);
        free(data);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    size_t owned_count = 0;
    int ok = 1;
    for (size_t i = 0; i < node_count && ok; i++) {
        if (cache_read_expect(&r, "node") != 0) { ok = 0; break; }
        CfPkgPackageNode *n = &nodes[i];
        char *crate_name = cache_read_text_value(&r, NULL);
        if (cache_read_size(&r, &n->import_len) != 0 || !crate_name ||
            n->import_len > strlen(crate_name)) r.failed = 1;
        char *package_name = cache_read_text_value(&r, NULL);
        char *version = cache_read_text_value(&r, NULL);
        char *language = cache_read_text_value(&r, NULL);
        char *root = cache_read_text_value(&r, NULL);
        char *source_path = cache_read_text_value(&r, NULL);
        char *source_kind = cache_read_text_value(&r, NULL);
        char *source_git = cache_read_text_value(&r, NULL);
        char *source_rev = cache_read_text_value(&r, NULL);
        size_t is_lib = 0, feature_count = 0, dep_count = 0;
        if (r.failed || !crate_name || !package_name || !version ||
            !language || !root || !source_path || !source_kind ||
            cache_read_size(&r, &is_lib) != 0 ||
            cache_read_size(&r, &feature_count) != 0 ||
            feature_count > 1024) {
            free(crate_name); free(package_name); free(version);
            free(language); free(root); free(source_path);
            free(source_kind); free(source_git); free(source_rev);
            ok = 0;
            break;
        }
        n->crate_name = crate_name;
        n->package_name = package_name;
        n->version = version;
        n->language = language;
        n->root = root;
        n->source_path = source_path;
        n->source_kind = source_kind;
        n->source_git = source_git;
        n->source_rev = source_rev;
        n->is_lib = is_lib ? 1 : 0;
        if (feature_count) {
            const char **features = (const char **)calloc(feature_count,
                                                          sizeof(*features));
            if (!features) { ok = 0; break; }
            n->features = features;
            for (size_t f = 0; f < feature_count; f++) {
                features[f] = cache_read_text_value(&r, NULL);
                n->feature_count++;
                if (r.failed || !features[f]) { ok = 0; break; }
            }
        }
        if (!ok) break;
        if (cache_read_size(&r, &dep_count) != 0 || dep_count > 1024) {
            ok = 0;
            break;
        }
        if (dep_count) {
            const char **dep_names = (const char **)calloc(dep_count,
                                                           sizeof(*dep_names));
            const char **dep_pkgs = (const char **)calloc(dep_count,
                                                          sizeof(*dep_pkgs));
            if (!dep_names || !dep_pkgs) {
                free(dep_names);
                free(dep_pkgs);
                ok = 0;
                break;
            }
            n->dep_names = dep_names;
            n->dep_package_names = dep_pkgs;
            n->dep_count = dep_count;
            for (size_t d = 0; d < dep_count; d++) {
                dep_names[d] = cache_read_text_value(&r, NULL);
                if (r.failed) { ok = 0; break; }
            }
            for (size_t d = 0; d < dep_count && ok; d++) {
                dep_pkgs[d] = cache_read_text_value(&r, NULL);
                if (r.failed) { ok = 0; break; }
            }
        }
        if (!ok) break;
        char *m_name = cache_read_text_value(&r, NULL);
        char *m_version = cache_read_text_value(&r, NULL);
        char *m_language = cache_read_text_value(&r, NULL);
        size_t m_disabled = 0;
        char *m_build_script = cache_read_text_value(&r, NULL);
        if (r.failed || !m_name || !m_version || !m_language ||
            cache_read_size(&r, &m_disabled) != 0) {
            free(m_name); free(m_version); free(m_language);
            free(m_build_script);
            ok = 0;
            break;
        }
        CfPkgManifest *m = cache_minimal_manifest(m_name, m_version, m_language,
                                                  m_build_script,
                                                  m_disabled ? 1 : 0);
        if (!m) {
            free(m_name); free(m_version); free(m_language);
            free(m_build_script);
            ok = 0;
            break;
        }
        n->manifest = m;
        owned[owned_count++] = m;
    }
    if (!ok || r.failed) {
        for (size_t i = 0; i < proc_macro_count; i++) free(proc_macro_names[i]);
        free(proc_macro_names);
        gs->nodes = nodes;
        gs->node_count = node_count;
        gs->node_cap = node_count;
        gs->states = states;
        gs->owned = owned;
        gs->owned_count = owned_count;
        gs->owned_cap = node_count;
        gs->owns_node_strings = 1;
        graph_storage_free(gs);
        free(data);
        return 0;
    }
    for (size_t i = 0; i < node_count; i++) states[i] = 2;
    gs->nodes = nodes;
    gs->node_count = node_count;
    gs->node_cap = node_count;
    gs->states = states;
    gs->owned = owned;
    gs->owned_count = owned_count;
    gs->owned_cap = node_count;
    gs->owns_node_strings = 1;
    gs->proc_macro_names = proc_macro_names;
    gs->proc_macro_count = proc_macro_count;
    gs->proc_macro_cap = proc_macro_count;
    out->nodes = gs->nodes;
    out->node_count = gs->node_count;
    out->root_index = root_index;
    out->proc_macro_names = (const char *const *)gs->proc_macro_names;
    out->proc_macro_count = gs->proc_macro_count;
    free(data);
    return 1;
}

static int node_closure_hash_rec(const CfPkgPackageGraph *graph,
                                 size_t index, int *state,
                                 char hashes[][65], char *error,
                                 size_t error_size) {
    if (index >= graph->node_count) return -1;
    if (state[index] == 2) return 0;
    if (state[index] == 1) return -1;
    state[index] = 1;
    const CfPkgPackageNode *n = &graph->nodes[index];
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cache_hash_kv(&ctx, "format", "cfpkg-check-node-v1");
    cache_hash_kv(&ctx, "cfpkg", CFPKG_VERSION);
    cache_hash_kv(&ctx, "crate", n->crate_name);
    cache_hash_kv(&ctx, "package", n->package_name);
    cache_hash_kv(&ctx, "version", n->version);
    cache_hash_kv(&ctx, "source_kind", n->source_kind);
    char tree[65];
    if (package_tree_checksum(n->root, tree, error, error_size) != 0)
        return -1;
    cache_hash_kv(&ctx, "tree", tree);
    if (n->feature_count) {
        const char **fs = (const char **)malloc(n->feature_count * sizeof(*fs));
        if (!fs) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        for (size_t i = 0; i < n->feature_count; i++) fs[i] = n->features[i];
        qsort(fs, n->feature_count, sizeof(*fs), cmp_cstr_ptr);
        for (size_t i = 0; i < n->feature_count; i++)
            cache_hash_kv(&ctx, "feature", fs[i]);
        free(fs);
    }
    if (n->dep_count) {
        const char **deps = (const char **)malloc(n->dep_count * sizeof(*deps));
        if (!deps) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        for (size_t i = 0; i < n->dep_count; i++) deps[i] = n->dep_names[i];
        qsort(deps, n->dep_count, sizeof(*deps), cmp_cstr_ptr);
        for (size_t i = 0; i < n->dep_count; i++) {
            cache_hash_kv(&ctx, "dep", deps[i]);
            size_t di = graph->node_count;
            for (size_t k = 0; k < graph->node_count; k++) {
                if (!strcmp(graph->nodes[k].crate_name, deps[i])) {
                    di = k;
                    break;
                }
            }
            if (di < graph->node_count) {
                if (node_closure_hash_rec(graph, di, state, hashes, error,
                                          error_size) != 0) {
                    free(deps);
                    return -1;
                }
                cache_hash_kv(&ctx, "dep_hash", hashes[di]);
            }
        }
        free(deps);
    }
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, hashes[index]);
    state[index] = 2;
    return 0;
}

static int compute_all_node_hashes(const CfPkgPackageGraph *graph,
                                   char (*hashes)[65], char *error,
                                   size_t error_size) {
    int *state = (int *)calloc(graph->node_count ? graph->node_count : 1,
                               sizeof(*state));
    if (!state) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int status = 0;
    for (size_t i = 0; i < graph->node_count; i++) {
        if (node_closure_hash_rec(graph, i, state, hashes, error,
                                  error_size) != 0) {
            status = -1;
            break;
        }
    }
    free(state);
    return status;
}

static int hash_check_cfg(const CfPkgBuildRequest *request,
                          const FeatureSet *features, char out[65],
                          char *error, size_t error_size) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cache_hash_kv(&ctx, "format", "cfpkg-check-cfg-v1");
    if (features && features->count) {
        const char **fs = (const char **)malloc(features->count * sizeof(*fs));
        if (!fs) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        for (size_t i = 0; i < features->count; i++) fs[i] = features->names[i];
        qsort(fs, features->count, sizeof(*fs), cmp_cstr_ptr);
        for (size_t i = 0; i < features->count; i++)
            cache_hash_kv(&ctx, "feature", fs[i]);
        free(fs);
    }
    for (size_t i = 0; i < request->profile->flag_count; i++)
        cache_hash_kv(&ctx, "profile_flag", request->profile->flags[i]);
    if (request->target) {
        cache_hash_kv(&ctx, "target", request->target->name);
        cache_hash_kv(&ctx, "backend", request->target->backend);
        for (size_t i = 0; i < request->target->flag_count; i++)
            cache_hash_kv(&ctx, "target_flag", request->target->flags[i]);
    }
    if (request->extra_cfg_count) {
        const char **cs = (const char **)malloc(request->extra_cfg_count *
                                                sizeof(*cs));
        if (!cs) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        for (size_t i = 0; i < request->extra_cfg_count; i++)
            cs[i] = request->extra_cfgs[i];
        qsort(cs, request->extra_cfg_count, sizeof(*cs), cmp_cstr_ptr);
        for (size_t i = 0; i < request->extra_cfg_count; i++)
            cache_hash_kv(&ctx, "cfg", cs[i]);
        free(cs);
    }
    for (size_t i = 0; i < request->env_dep_count; i++) {
        cache_hash_kv(&ctx, "env_dep_name", request->env_dep_names[i]);
        cache_hash_kv(&ctx, "env_dep_hash", request->env_dep_hashes[i]);
    }
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
    return 0;
}

static int node_check_cache_key(const CfPkgPackageGraph *graph,
                                const char hashes[][65], size_t index,
                                const char *cfg_sig, char out[65]) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cache_hash_kv(&ctx, "format", "cfpkg-check-v1");
    cache_hash_kv(&ctx, "cfpkg", CFPKG_VERSION);
    cache_hash_kv(&ctx, "node", hashes[index]);
    cache_hash_kv(&ctx, "crate", graph->nodes[index].crate_name);
    cache_hash_kv(&ctx, "cfg", cfg_sig);
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
    return 0;
}

static int read_check_cache_metadata(const char *path, char cfabric_id[65]) {
    char *data = NULL;
    size_t length = 0;
    char error[128];
    if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0)
        return 0;
    CacheReader r;
    r.p = data;
    r.end = data + length;
    r.failed = 0;
    int ok = 0;
    if (cache_read_expect(&r, "cfpkg-check-v1") == 0) {
        size_t n = 0;
        char *line = cache_read_line_raw(&r, &n);
        if (line && n > 8 && !memcmp(line, "cfabric ", 8)) {
            size_t idlen = n - 8;
            if (idlen >= 65) idlen = 64;
            memcpy(cfabric_id, line + 8, idlen);
            cfabric_id[idlen] = '\0';
            ok = 1;
        }
        free(line);
    }
    free(data);
    return ok;
}

static int write_check_cache_metadata(const char *path, const char *cfabric_id,
                                      char *error, size_t error_size) {
    char text[256];
    int n = snprintf(text, sizeof(text), "cfpkg-check-v1\ncfabric %s\n",
                     cfabric_id);
    if (n <= 0 || (size_t)n >= sizeof(text)) {
        snprintf(error, error_size, "invalid check cache metadata");
        return -1;
    }
    return cfpkg_write_file_atomic(path, text, (size_t)n, error, error_size);
}

static int collect_trusted_crates(const CfPkgPackageGraph *graph,
                                  const char hashes[][65], const char *cfg_sig,
                                  const char *cfabric_id, int assume,
                                  const BuildOptions *opts,
                                  char ***out_names, size_t *out_count,
                                  char *error, size_t error_size) {
    *out_names = NULL;
    *out_count = 0;
    if (cfpkg_cache_disabled() || graph->root_index >= graph->node_count)
        return 0;
    /* A symbol or resolution trace can target items in any dependency; keep
     * the full graph active when those development options are present. */
    if (opts && (opts->filter_symbol || opts->trace_resolution))
        return 0;
    const CfPkgPackageNode *root = &graph->nodes[graph->root_index];
    char **names = (char **)calloc(graph->node_count, sizeof(*names));
    if (!names) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    size_t count = 0;
    for (size_t i = 0; i < graph->node_count; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        if (i == graph->root_index || !strcmp(node->root, root->root))
            continue;
        /* Reuse a cached dependency check for development runs, but never
         * trust a dependency explicitly targeted by --unit/--file. */
        if (opts && opts->unit &&
            (strstr(node->crate_name, opts->unit) ||
             (node->source_path && strstr(node->source_path, opts->unit)) ||
             (node->root && strstr(node->root, opts->unit))))
            continue;
        if (opts && opts->filter_file &&
            ((node->source_path && strstr(node->source_path, opts->filter_file)) ||
             (node->root && strstr(node->root, opts->filter_file))))
            continue;
        char key[65];
        node_check_cache_key(graph, hashes, i, cfg_sig, key);
        char filename[96];
        snprintf(filename, sizeof(filename), "%s.ok", key);
        char *meta_path = cfpkg_cache_path("checks", filename, error,
                                            error_size);
        if (!meta_path) {
            for (size_t j = 0; j < count; j++) free(names[j]);
            free(names);
            return -1;
        }
        char stored_cfabric[65];
        int hit = read_check_cache_metadata(meta_path, stored_cfabric);
        free(meta_path);
        if (!hit) continue;
        if (!assume && strcmp(stored_cfabric, cfabric_id) != 0) continue;
        names[count] = dup_text(node->crate_name, strlen(node->crate_name));
        if (!names[count]) {
            for (size_t j = 0; j < count; j++) free(names[j]);
            free(names);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        count++;
    }
    *out_names = names;
    *out_count = count;
    return 0;
}

static int update_check_cache_from_status(const CfPkgPackageGraph *graph,
                                          const char hashes[][65],
                                          const char *cfg_sig,
                                          const char *cfabric_id,
                                          const char *status_path,
                                          char *error, size_t error_size) {
    if (cfpkg_cache_disabled() || !status_path || !status_path[0] ||
        graph->root_index >= graph->node_count)
        return 0;
    char *data = NULL;
    size_t length = 0;
    char local_error[128];
    if (cfpkg_read_file(status_path, &data, &length, local_error,
                        sizeof(local_error)) != 0)
        return 0;
    const CfPkgPackageNode *root = &graph->nodes[graph->root_index];
    char *cursor = data;
    int status = 0;
    while (cursor && *cursor) {
        char *line = cursor;
        char *nl = strchr(cursor, '\n');
        if (nl) {
            *nl = '\0';
            cursor = nl + 1;
        } else {
            cursor = NULL;
        }
        size_t ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\r' || line[ll - 1] == ' '))
            line[--ll] = '\0';
        if (strncmp(line, "done ", 5) != 0) continue;
        const char *crate = line + 5;
        for (size_t i = 0; i < graph->node_count; i++) {
            const CfPkgPackageNode *node = &graph->nodes[i];
            if (i == graph->root_index || !strcmp(node->root, root->root) ||
                strcmp(node->crate_name, crate) != 0)
                continue;
            char key[65];
            node_check_cache_key(graph, hashes, i, cfg_sig, key);
            char filename[96];
            snprintf(filename, sizeof(filename), "%s.ok", key);
            char *meta_path = cfpkg_cache_path("checks", filename, error,
                                                error_size);
            if (!meta_path) {
                status = -1;
                break;
            }
            if (write_check_cache_metadata(meta_path, cfabric_id, error,
                                           error_size) != 0)
                status = -1;
            free(meta_path);
            break;
        }
        if (status != 0) break;
    }
    free(data);
    return status;}

static int collect_build_script_cfgs(unsigned depth, const char *workspace,
                                     const CfPkgPackageGraph *graph, char root_checksum[65],
                                     const CfPkgProfile *profile,
                                     const CfPkgTarget *target,
                                     const char *target_dir,
                                     const char *cfabric_path, const char *cfabric_id,
                                     ScriptCfgList *out, ScriptEnvList *env_out,
                                     char *error, size_t error_size);

/* A build script is a separate host binary. Borrow the package metadata,
 * but never link its target library or activate target-only dependencies. */
static int compile_host_script(unsigned depth, const CfPkgProfile *profile,
                               const char *compiler_id, const CfPkgPackageNode *node,
                               const char *workspace,
                               const char *compiler, char *script, char *binary,
                               const char *cache_dir) {
    const CfPkgManifest *m = node->manifest;
    if (!m->build_dependency_count) {
        char *args[] = {(char *)compiler, "-o", binary, script, NULL};
        return cfpkg_run_process(args);
    }
    if (depth >= 12) {
        errorf("build dependency cycle or excessive nesting at '%s'", m->name);
        return 1;
    }
    CfPkgManifest host = *m;
    host.build_disabled = 1;
    host.build_dependency_count = 0;
    host.has_lib = 0;
    host.dependencies = m->build_dependencies;
    host.dependency_count = m->build_dependency_count;
    host.feature_count = 0;
    LoadedPackage pkg = {0};
    pkg.root = (char *)node->root;
    pkg.workspace_root = (char *)workspace;
    pkg.manifest = &host;
    const char *source = m->build_script_path ? m->build_script_path : "build.rs";
    int status = build_package_graph(&pkg, 0, 0, "build_script_build", source, NULL, 0);
    ScriptCfgList cfgs = {0};
    ScriptEnvList envs = {0};
    char checksum[65] = {0};
    char detail[512] = {0};
    if (!status && collect_build_script_cfgs(depth + 1, workspace, &pkg.graph, checksum,
                                             profile, &k_host_target, cache_dir, compiler,
                                             compiler_id, &cfgs, &envs, detail, sizeof(detail))) {
        errorf("host dependencies of '%s': %s", m->name, detail);
        status = 1;
    }
    if (!status) {
        char *path = join_path(cache_dir, "host-crates.txt");
        CfPkgBuildRequest request = {0};
        request.extra_cfgs = (const char *const *)cfgs.items;
        request.extra_cfg_crates = (const char *const *)cfgs.crates;
        request.extra_cfg_count = cfgs.count;
        request.env_names = (const char *const *)envs.names;
        request.env_values = (const char *const *)envs.values;
        request.env_crates = (const char *const *)envs.crates;
        request.env_count = envs.count;
        if (!path || cfpkg_rust_write_crate_graph(&pkg.graph, &request, NULL, path,
                                                   detail, sizeof(detail))) {
            errorf("cannot write host graph: %s", path ? detail : "out of memory");
            status = 1;
        } else {
            char *args[] = {(char *)compiler, "--grow-buffers", "--crate-graph",
                            path, "-o", binary, script, NULL};
            status = cfpkg_run_process(args);
        }
        free(path);
    }
    script_cfg_list_free(&cfgs);
    script_env_list_free(&envs);
    reset_package_graph(&pkg);
    return status;
}

static int collect_build_script_cfgs(unsigned depth, const char *workspace,
                                     const CfPkgPackageGraph *graph, char root_checksum[65],
                                     const CfPkgProfile *profile,
                                     const CfPkgTarget *target,
                                     const char *target_dir,
                                     const char *cfabric_path, const char *cfabric_id,
                                     ScriptCfgList *out, ScriptEnvList *env_out,
                                     char *error, size_t error_size) {
    char *build_root = join_path(target_dir, "cfg/build");
    if (!build_root) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < graph->node_count; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        int duplicate_root = 0;
        for (size_t k = 0; k < i; k++) {
            if (!strcmp(graph->nodes[k].root, node->root)) {
                duplicate_root = 1;
                break;
            }
        }
        if (duplicate_root) continue;
        const CfPkgManifest *manifest = node->manifest;
        if (!manifest || manifest->build_disabled) continue;
        char *script_abs = NULL;
        if (manifest->build_script_path) {
            script_abs = resolve_relative_path(node->root,
                                               manifest->build_script_path);
            if (!script_abs) {
                snprintf(error, error_size, "out of memory");
                script_cfg_list_free(out);
                free(build_root);
                return -1;
            }
            if (!cfpkg_is_regular_file(script_abs)) {
                snprintf(error, error_size,
                         "build script '%s' for package '%s' not found",
                         manifest->build_script_path, manifest->name);
                free(script_abs);
                script_cfg_list_free(out);
                free(build_root);
                return -1;
            }
        } else {
            const CfPkgProvider *node_provider =
                manifest->language ? cfpkg_provider_find(manifest->language) : NULL;
            if (!node_provider || !node_provider->build_script_name)
                continue;
            char *candidate = join_path(node->root, node_provider->build_script_name);
            if (!candidate) {
                snprintf(error, error_size, "out of memory");
                script_cfg_list_free(out);
                free(build_root);
                return -1;
            }
            if (!cfpkg_is_regular_file(candidate)) {
                free(candidate);
                continue;
            }
            script_abs = candidate;
        }
        root_checksum[0] = 0;
        char script_hash[65];
        if (hash_file_hex(script_abs, script_hash, error, error_size) != 0) {
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            return -1;
        }
        char *manifest_path = package_manifest_path(node->root);
        if (!manifest_path) {
            snprintf(error, error_size, "out of memory");
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            return -1;
        }
        char manifest_hash[65];
        if (hash_file_hex(manifest_path, manifest_hash, error,
                          error_size) != 0) {
            free(manifest_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            return -1;
        }
        free(manifest_path);
        char cache_key[17];
        build_script_cache_key(node->root, cache_key);
        size_t cache_len = strlen(build_root) + strlen(cache_key) + 20;
        char *cache_dir = (char *)malloc(cache_len);
        char *bin_path = (char *)malloc(cache_len + 16);
        char *out_dir = (char *)malloc(cache_len + 16);
        char *state_path = (char *)malloc(cache_len + 16);
        if (!cache_dir || !bin_path || !out_dir || !state_path) {
            snprintf(error, error_size, "out of memory");
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            return -1;
        }
        snprintf(cache_dir, cache_len, "%s/%s", build_root, cache_key);
        snprintf(bin_path, cache_len + 16, "%s/build", cache_dir);
        snprintf(out_dir, cache_len + 16, "%s/out", cache_dir);
        snprintf(state_path, cache_len + 16, "%s/state", cache_dir);

        char compile_fp[65];
        CfPkgSha256 compile_ctx;
        cfpkg_sha256_init(&compile_ctx);
        sha_update_text(&compile_ctx, "cfpkg-build-script-compile-v2");
        sha_update_text(&compile_ctx, CFPKG_VERSION);
        sha_update_text(&compile_ctx, script_abs);
        sha_update_text(&compile_ctx, script_hash);
        sha_update_text(&compile_ctx, cfabric_path);
        sha_update_text(&compile_ctx, cfabric_id);
        unsigned char compile_digest[32];
        cfpkg_sha256_final(&compile_ctx, compile_digest);
        cfpkg_sha256_hex(compile_digest, compile_fp);

        BuildScriptState state;
        int have_state = build_state_load(state_path, &state) == 0;
        /* The script-only cache does not track transitive host sources. */
        int need_compile = manifest->build_dependency_count || !*cfabric_id || !have_state ||
                           strcmp(state.compile_fp, compile_fp) != 0 ||
                           !cfpkg_is_regular_file(bin_path) ||
                           access(bin_path, X_OK) != 0;
        int need_run = need_compile || !have_state ||
                       strcmp(state.manifest_fp, manifest_hash) != 0 ||
                       !cfpkg_is_directory(out_dir);
        if (have_state && !need_run) {
            if (state.watch_count > 0) {
                for (size_t w = 0; w < state.watch_count && !need_run; w++) {
                    char current[65];
                    char hash_error[256];
                    if (hash_path_value(state.watches[w].path, current,
                                        hash_error, sizeof(hash_error)) != 0 ||
                        strcmp(current, state.watches[w].hash) != 0)
                        need_run = 1;
                }
            } else if (!state.has_package_fp) {
                need_run = 1;
            } else {
                char package_fp[65];
                char tree_error[256];
                if (package_tree_checksum(node->root, package_fp,
                                          tree_error, sizeof(tree_error)) != 0 ||
                    strcmp(package_fp, state.package_fp) != 0)
                    need_run = 1;
            }
        }
        if (have_state && !need_run) {
            for (size_t e = 0; e < state.env_count && !need_run; e++) {
                char current[65];
                env_value_hash(state.envs[e].name, current);
                if (strcmp(current, state.envs[e].hash) != 0) need_run = 1;
            }
        }
        if (have_state && !need_run) {
            for (size_t c = 0; c < state.cfg_count; c++) {
                if (script_cfg_add_owner(out, state.cfgs[c],
                                         node->crate_name, error,
                                         error_size) != 0) {
                    build_state_free(&state);
                    free(cache_dir);
                    free(bin_path);
                    free(out_dir);
                    free(state_path);
                    free(script_abs);
                    script_cfg_list_free(out);
                    free(build_root);
                    return -1;
                }
            }
            if (script_env_add(env_out, "OUT_DIR", 7, out_dir,
                               node->crate_name, error, error_size) != 0) {
                build_state_free(&state);
                free(cache_dir);
                free(bin_path);
                free(out_dir);
                free(state_path);
                free(script_abs);
                script_cfg_list_free(out);
                script_env_list_free(env_out);
                free(build_root);
                return -1;
            }
            if (node->manifest && node->manifest->version &&
                script_env_add(env_out, "CARGO_PKG_VERSION", 17,
                               node->manifest->version,
                               node->crate_name, error, error_size) != 0) {
                build_state_free(&state);
                free(cache_dir);
                free(bin_path);
                free(out_dir);
                free(state_path);
                free(script_abs);
                script_cfg_list_free(out);
                script_env_list_free(env_out);
                free(build_root);
                return -1;
            }
            for (size_t r = 0; r < state.rustc_env_count; r++) {
                if (script_env_add(env_out, state.rustc_env_names[r],
                                   strlen(state.rustc_env_names[r]),
                                   state.rustc_env_values[r],
                                   node->crate_name, error,
                                   error_size) != 0) {
                    build_state_free(&state);
                    free(cache_dir);
                    free(bin_path);
                    free(out_dir);
                    free(state_path);
                    free(script_abs);
                    script_cfg_list_free(out);
                    script_env_list_free(env_out);
                    free(build_root);
                    return -1;
                }
            }
            build_state_free(&state);
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            continue;
        }
        /* Preserve the input version the script is about to consume. A
         * concurrent edit must not be cached as already processed. */
        for (size_t i = 0; i < state.watch_count; i++) {
            char hash_error[256];
            if (hash_path_value(state.watches[i].path, state.watches[i].hash,
                                hash_error, sizeof(hash_error)) != 0)
                strcpy(state.watches[i].hash, "unreadable");
        }

        if (cfpkg_mkdir_p(cache_dir, error, error_size) != 0 ||
            cfpkg_remove_tree(out_dir, error, error_size) != 0 ||
            cfpkg_mkdir_p(out_dir, error, error_size) != 0) {
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            build_state_free(&state);
            return -1;
        }
        char cwd[4096];
        if (!getcwd(cwd, sizeof(cwd))) {
            snprintf(error, error_size, "cannot determine current directory: %s",
                     strerror(errno));
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            build_state_free(&state);
            return -1;
        }
        if (chdir(node->root) != 0) {
            snprintf(error, error_size, "cannot enter package directory '%s': %s",
                     node->root, strerror(errno));
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            build_state_free(&state);
            return -1;
        }
        SavedEnvList saved_env;
        if (save_build_script_env(&saved_env) != 0) {
            snprintf(error, error_size, "out of memory");
            (void)restore_cwd(cwd, NULL, 0);
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            build_state_free(&state);
            return -1;
        }
        set_build_script_env(node, profile, target, out_dir, cfabric_path);
        /* The compiler itself must not enter its rustc-compat CLI mode while
         * compiling the build script; only the script and its child probes
         * see CFABRIC_AS_RUSTC. */
        unsetenv("CFABRIC_AS_RUSTC");
        if (need_compile) {
            unlink(bin_path);
            int rc = compile_host_script(depth, profile, cfabric_id, node, workspace,
                                         cfabric_path, script_abs,
                                         bin_path, cache_dir);
            if (rc != 0 || !cfpkg_is_regular_file(bin_path)) {
                restore_build_script_env(&saved_env);
                snprintf(error, error_size,
                         "failed to compile build script for package '%s' (exit %d)",
                         manifest->name, rc != 0 ? rc : 1);
                (void)restore_cwd(cwd, NULL, 0);
                free(cache_dir);
                free(bin_path);
                free(out_dir);
                free(state_path);
                free(script_abs);
                script_cfg_list_free(out);
                free(build_root);
                build_state_free(&state);
                return -1;
            }
        }
        setenv("CFABRIC_AS_RUSTC", "1", 1);
        char *output = NULL;
        size_t output_len = 0;
        char *run_argv[] = {bin_path, NULL};
        int rc = cfpkg_run_capture(run_argv, &output, &output_len);
        restore_build_script_env(&saved_env);
        if (rc != 0)
            snprintf(error, error_size,
                     "build script for package '%s' failed (exit %d)",
                     manifest->name, rc);
        if (restore_cwd(cwd, error, error_size) != 0 || rc != 0) {
            free(output);
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            build_state_free(&state);
            return -1;
        }
        ScriptCfgList produced;
        memset(&produced, 0, sizeof(produced));
        ScriptEnvList produced_envs;
        memset(&produced_envs, 0, sizeof(produced_envs));
        DirList watched_specs;
        DirList env_specs;
        memset(&watched_specs, 0, sizeof(watched_specs));
        memset(&env_specs, 0, sizeof(env_specs));
        int parse_failed = 0;
        if (output) {
            char *cursor = output;
            while (cursor && *cursor) {
                char *line = cursor;
                char *nl = strchr(cursor, '\n');
                if (nl) {
                    *nl = '\0';
                    cursor = nl + 1;
                } else {
                    cursor = NULL;
                }
                size_t len = strlen(line);
                while (len > 0 && line[len - 1] == '\r') line[--len] = '\0';
                if (strncmp(line, "cargo:", 6) != 0) continue;
                const char *directive = line + 6;
                if (*directive == ':') directive++;
                if (!strncmp(directive, "rustc-cfg=", 10)) {
                    if (script_cfg_add_owner(&produced, directive + 10,
                                             node->crate_name, error,
                                             error_size) != 0) {
                        parse_failed = 1;
                        break;
                    }
                } else if (!strncmp(directive, "warning=", 8)) {
                    fprintf(stderr, "warning: %s: %s\n", manifest->name,
                            directive + 8);
                } else if (!strncmp(directive, "rerun-if-changed=", 17)) {
                    const char *spec = directive + 17;
                    if (*spec && dirlist_add(&watched_specs, spec) != 0) {
                        snprintf(error, error_size, "out of memory");
                        parse_failed = 1;
                        break;
                    }
                } else if (!strncmp(directive, "rerun-if-env-changed=", 21)) {
                    const char *spec = directive + 21;
                    if (*spec && dirlist_add(&env_specs, spec) != 0) {
                        snprintf(error, error_size, "out of memory");
                        parse_failed = 1;
                        break;
                    }
                } else if (!strncmp(directive, "rustc-check-cfg=", 16)) {
                    /* Accepted and ignored. */
                } else if (!strncmp(directive, "rustc-env=", 10)) {
                    const char *pair = directive + 10;
                    const char *eq = strchr(pair, '=');
                    if (!eq || eq == pair) {
                        snprintf(error, error_size,
                                 "invalid cargo:rustc-env directive '%.*s'",
                                 (int)(strlen(directive) - 10), pair);
                        parse_failed = 1;
                        break;
                    }
                    if (script_env_add(&produced_envs, pair,
                                       (size_t)(eq - pair), eq + 1,
                                       node->crate_name, error,
                                       error_size) != 0) {
                        parse_failed = 1;
                        break;
                    }
                } else if (!strncmp(directive, "rustc-link-lib=", 15) ||
                           !strncmp(directive, "rustc-link-search=", 18)) {
                    fprintf(stderr,
                            "warning: %s: build script directive '%.*s' is not supported\n",
                            manifest->name,
                            (int)(strchr(directive, '=') - directive + 1),
                            directive);
                }
            }
            free(output);
        }
        if (parse_failed) {
            dirlist_free(&watched_specs);
            dirlist_free(&env_specs);
            script_cfg_list_free(&produced);
            script_env_list_free(&produced_envs);
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            build_state_free(&state);
            return -1;
        }
        BuildScriptState new_state;
        memset(&new_state, 0, sizeof(new_state));
        snprintf(new_state.compile_fp, sizeof(new_state.compile_fp), "%s",
                 compile_fp);
        snprintf(new_state.manifest_fp, sizeof(new_state.manifest_fp), "%s",
                 manifest_hash);
        int state_ok = 1;
        for (size_t c = 0; c < produced.count && state_ok; c++) {
            if (build_state_add_cfg(&new_state, produced.items[c]) != 0)
                state_ok = 0;
        }
        for (size_t r = 0; r < produced_envs.count && state_ok; r++) {
            if (build_state_add_rustc_env(&new_state, produced_envs.names[r],
                                          produced_envs.values[r]) != 0)
                state_ok = 0;
        }
        for (size_t w = 0; w < watched_specs.count && state_ok; w++) {
            const char *spec = watched_specs.items[w];
            char *resolved;
            if (spec[0] == '/')
                resolved = normalize_abs_path(spec);
            else {
                char *joined = join_path(node->root, spec);
                resolved = joined ? normalize_abs_path(joined) : NULL;
                free(joined);
            }
            if (!resolved) {
                state_ok = 0;
                break;
            }
            char hash[65];
            size_t previous = 0;
            while (previous < state.watch_count &&
                   strcmp(state.watches[previous].path, resolved))
                previous++;
            if (previous < state.watch_count && !path_in_dir(resolved, target_dir)) {
                snprintf(hash, sizeof(hash), "%s", state.watches[previous].hash);
            } else if (hash_path_value(resolved, hash, error, error_size) != 0) {
                state_ok = 0;
            }
            if (state_ok && build_state_add_watch(&new_state, hash, resolved) != 0)
                state_ok = 0;
            free(resolved);
        }
        for (size_t e = 0; e < env_specs.count && state_ok; e++) {
            char hash[65];
            env_value_hash(env_specs.items[e], hash);
            if (build_state_add_env(&new_state, hash, env_specs.items[e]) != 0)
                state_ok = 0;
        }
        if (state_ok && new_state.watch_count == 0) {
            if (package_tree_checksum(node->root, new_state.package_fp, error,
                                      error_size) != 0)
                state_ok = 0;
            else
                new_state.has_package_fp = 1;
        }
        if (state_ok && build_state_save(state_path, &new_state) != 0) {
            snprintf(error, error_size, "out of memory");
            state_ok = 0;
        }
        build_state_free(&state);
        build_state_free(&new_state);
        dirlist_free(&watched_specs);
        dirlist_free(&env_specs);
        if (!state_ok) {
            script_cfg_list_free(&produced);
            script_env_list_free(&produced_envs);
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            free(build_root);
            return -1;
        }
        for (size_t c = 0; c < produced.count; c++) {
            if (script_cfg_add_owner(out, produced.items[c],
                                     produced.crates[c], error,
                                     error_size) != 0) {
                script_cfg_list_free(&produced);
                script_env_list_free(&produced_envs);
                free(cache_dir);
                free(bin_path);
                free(out_dir);
                free(state_path);
                free(script_abs);
                script_cfg_list_free(out);
                script_env_list_free(env_out);
                free(build_root);
                return -1;
            }
        }
        if (script_env_add(env_out, "OUT_DIR", 7, out_dir,
                           node->crate_name, error, error_size) != 0) {
            script_cfg_list_free(&produced);
            script_env_list_free(&produced_envs);
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            script_env_list_free(env_out);
            free(build_root);
            return -1;
        }
        if (node->manifest && node->manifest->version &&
            script_env_add(env_out, "CARGO_PKG_VERSION", 17,
                           node->manifest->version,
                           node->crate_name, error, error_size) != 0) {
            script_cfg_list_free(&produced);
            script_env_list_free(&produced_envs);
            free(cache_dir);
            free(bin_path);
            free(out_dir);
            free(state_path);
            free(script_abs);
            script_cfg_list_free(out);
            script_env_list_free(env_out);
            free(build_root);
            return -1;
        }
        for (size_t r = 0; r < produced_envs.count; r++) {
            if (script_env_add(env_out, produced_envs.names[r],
                               strlen(produced_envs.names[r]),
                               produced_envs.values[r],
                               node->crate_name, error,
                               error_size) != 0) {
                script_cfg_list_free(&produced);
                script_env_list_free(&produced_envs);
                free(cache_dir);
                free(bin_path);
                free(out_dir);
                free(state_path);
                free(script_abs);
                script_cfg_list_free(out);
                script_env_list_free(env_out);
                free(build_root);
                return -1;
            }
        }
        script_cfg_list_free(&produced);
        script_env_list_free(&produced_envs);
        free(cache_dir);
        free(bin_path);
        free(out_dir);
        free(state_path);
        free(script_abs);
    }
    free(build_root);
    /* Keep cfg values and their owning crate names aligned while sorting. */
    for (size_t i = 1; i < out->count; i++) {
        char *item = out->items[i];
        char *crate = out->crates[i];
        size_t j = i;
        while (j > 0) {
            int cmp = strcmp(out->items[j - 1], item);
            if (cmp == 0)
                cmp = strcmp(out->crates[j - 1], crate);
            if (cmp <= 0) break;
            out->items[j] = out->items[j - 1];
            out->crates[j] = out->crates[j - 1];
            j--;
        }
        out->items[j] = item;
        out->crates[j] = crate;
    }
    return 0;
}

static void fp_kv(CfPkgSha256 *ctx, const char *key, const char *value) {
    sha_update_text(ctx, key);
    sha_update_text(ctx, value ? value : "");
}

static int compute_build_fingerprint(const LoadedPackage *pkg,
                                     const CfPkgProfile *profile,
                                     const CfPkgPackageGraph *graph,
                                     const CfPkgTarget *target,
                                     const FeatureSet *features,
                                     const BuildSpec *spec,
                                     const ScriptCfgList *build_cfgs,
                                     const ScriptEnvList *build_envs,
                                     const char *cfabric_path, const char *cfabric_id,
                                     const char *target_dir, int check_only, int test_mode,
                                     char hex[65], char *error, size_t error_size) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    const CfPkgManifest *manifest = pkg->manifest;
    sha_update_text(&ctx, "cfpkg-build-v2");
    fp_kv(&ctx, "cfpkg", CFPKG_VERSION);
    fp_kv(&ctx, "manifest.name", manifest->name);
    fp_kv(&ctx, "manifest.version", manifest->version);
    fp_kv(&ctx, "manifest.kind", manifest->kind);
    fp_kv(&ctx, "manifest.language", manifest->language);
    fp_kv(&ctx, "build.kind", spec->is_lib ? "lib" : "bin");
    fp_kv(&ctx, "build.name", spec->name);
    fp_kv(&ctx, "build.path", spec->path);
    fp_kv(&ctx, "profile.name", profile->name);
    fp_kv(&ctx, "profile.debug", profile->debug ? "1" : "0");
    for (size_t i = 0; i < profile->flag_count; i++)
        fp_kv(&ctx, "profile.flag", profile->flags[i]);
    fp_kv(&ctx, "target.name", target->name);
    fp_kv(&ctx, "target.backend", target->backend);
    for (size_t i = 0; i < target->flag_count; i++)
        fp_kv(&ctx, "target.flag", target->flags[i]);
    for (size_t i = 0; i < features->count; i++)
        fp_kv(&ctx, "feature", features->names[i]);
    for (size_t i = 0; i < build_cfgs->count; i++)
        fp_kv(&ctx, "build.cfg", build_cfgs->items[i]);
    for (size_t i = 0; i < build_envs->count; i++) {
        fp_kv(&ctx, "build.env.name", build_envs->names[i]);
        fp_kv(&ctx, "build.env.value", build_envs->values[i]);
    }
    fp_kv(&ctx, "mode.check", check_only ? "1" : "0");
    fp_kv(&ctx, "mode.test", test_mode ? "1" : "0");
    fp_kv(&ctx, "cfabric.path", cfabric_path);
    {
        const char *dev_reuse = getenv("CFPKG_DEV_REUSE");
        if (!dev_reuse || !*dev_reuse || !strcmp(dev_reuse, "0"))
            fp_kv(&ctx, "cfabric", cfabric_id);
        else
            fp_kv(&ctx, "cfabric", "dev-reuse");
    }
#ifdef __APPLE__
    /* CFabric embeds the deployment target in Mach-O objects. */
    fp_kv(&ctx, "MACOSX_DEPLOYMENT_TARGET", getenv("MACOSX_DEPLOYMENT_TARGET"));
#endif
    if (!graph) {
        snprintf(error, error_size, "missing package graph");
        return -1;
    }
    char count_buf[64];
    snprintf(count_buf, sizeof(count_buf), "%zu", graph->node_count);
    fp_kv(&ctx, "graph.count", count_buf);
    for (size_t i = 0; i < graph->node_count; i++) {
        const CfPkgPackageNode *node = &graph->nodes[i];
        fp_kv(&ctx, "node.crate", node->crate_name);
        fp_kv(&ctx, "node.name", node->package_name);
        fp_kv(&ctx, "node.version", node->version);
        fp_kv(&ctx, "node.language", node->language);
        fp_kv(&ctx, "node.root", node->root);
        fp_kv(&ctx, "node.source", node->source_path);
        fp_kv(&ctx, "node.is_lib", node->is_lib ? "1" : "0");
        for (size_t j = 0; j < node->dep_count; j++)
            fp_kv(&ctx, "node.dep", node->dep_names[j]);
        for (size_t j = 0; j < node->feature_count; j++)
            fp_kv(&ctx, "node.feature", node->features[j]);
        char checksum[65];
        if (pkg->root_checksum[0] && !strcmp(node->root, pkg->target_base))
            memcpy(checksum, pkg->root_checksum, sizeof(checksum));
        else if (package_tree_checksum(node->root, checksum, error, error_size) != 0)
            return -1;
        fp_kv(&ctx, "node.checksum", checksum);
        /* Explicit input lists always cover the root target's entry. */
        if (!manifest->input_count || i != graph->root_index || test_mode) {
            if (hash_file_hex(node->source_path, checksum, error, error_size) != 0)
                return -1;
            fp_kv(&ctx, "node.source.checksum", checksum);
        }
        char out_path[CFPKG_PATH_MAX];
        if (node->manifest && !node->manifest->build_disabled &&
            build_script_cache_path(out_path, sizeof(out_path), target_dir,
                                    node->root, "out") == 0 &&
            cfpkg_is_directory(out_path)) {
            if (package_tree_checksum(out_path, checksum, error, error_size) != 0)
                return -1;
            fp_kv(&ctx, "node.build-output", checksum);
        }
    }
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, hex);
    return 0;
}

static int fingerprint_file_matches(const char *path, const char *expected) {
    char *data = NULL;
    size_t length = 0;
    char error[128];
    if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0)
        return 0;
    size_t want = strlen(expected);
    while (length > 0 && (data[length - 1] == '\n' || data[length - 1] == '\r' ||
                          data[length - 1] == ' ' || data[length - 1] == '\t'))
        length--;
    int match = length == want && !memcmp(data, expected, want);
    free(data);
    return match;
}

static int build_with_packages(const CfPkgProvider *provider, const CfPkgBuildRequest *request,
                               size_t pkg_count, char *error, size_t error_size) {
    if (!pkg_count) return provider->build(request, error, error_size);

    CfPkgProfile profile = *request->profile;
    profile.flags = calloc(profile.flag_count + 2 * pkg_count, sizeof(*profile.flags));
    if (!profile.flags) {
        snprintf(error, error_size, "out of memory");
        return 1;
    }
    for (size_t i = 0; i < profile.flag_count; i++)
        profile.flags[i] = request->profile->flags[i];
    for (size_t i = 0; i < request->graph->node_count; i++) {
        const CfPkgManifest *m = request->graph->nodes[i].manifest;
        for (size_t j = 0; j < m->pkg_config_count; j++) {
            profile.flags[profile.flag_count++] = "--pkg";
            profile.flags[profile.flag_count++] = m->pkg_config[j];
        }
        if (!request->check_only && !strcmp(request->build_kind, "bin")) {
            for (size_t j = 0; j < m->framework_count; j++) {
                profile.flags[profile.flag_count++] = "-framework";
                profile.flags[profile.flag_count++] = m->frameworks[j];
            }
        }
    }
    CfPkgBuildRequest build = *request;
    build.profile = &profile;
    int status = provider->build(&build, error, error_size);
    free(profile.flags);
    return status;
}

static const char *env_dep_value(const ScriptEnvList *envs, const char *name) {
    if (envs) {
        for (size_t i = 0; i < envs->count; i++)
            if (!strcmp(envs->names[i], name)) return envs->values[i];
    }
    return getenv(name);
}

static void env_dep_hash_value(const char *value, char out[65]) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cfpkg_sha256_update(&ctx, "cfpkg-env-v1", 12);
    if (value) {
        cfpkg_sha256_update(&ctx, "d", 1);
        cfpkg_sha256_update(&ctx, value, strlen(value));
    } else {
        cfpkg_sha256_update(&ctx, "u", 1);
    }
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
}

static void env_dep_free(char **names, char **hashes, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(names ? names[i] : NULL);
        free(hashes ? hashes[i] : NULL);
    }
    free(names);
    free(hashes);
}

static int env_dep_read_snapshot(const char *path, const ScriptEnvList *envs,
                                 char ***names_out, char ***hashes_out,
                                 size_t *count_out, int *changed,
                                 char *error, size_t error_size) {
    *names_out = NULL;
    *hashes_out = NULL;
    *count_out = 0;
    *changed = 0;
    if (!cfpkg_is_regular_file(path)) return 0;
    char *data = NULL;
    size_t length = 0;
    if (cfpkg_read_file(path, &data, &length, error, error_size) != 0)
        return -1;
    char **names = NULL, **hashes = NULL;
    size_t count = 0, cap = 0;
    const char *p = data, *end = data + length;
    int failed = 0;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        const char *line = p;
        while (line < line_end && (*line == ' ' || *line == '\t' || *line == '\r'))
            line++;
        while (line_end > line &&
               (line_end[-1] == ' ' || line_end[-1] == '\t' || line_end[-1] == '\r'))
            line_end--;
        p = nl ? nl + 1 : end;
        if (line == line_end) continue;
        const char *tok_end = line;
        while (tok_end < line_end && *tok_end != ' ' && *tok_end != '\t')
            tok_end++;
        const char *hash_start = tok_end;
        while (hash_start < line_end && (*hash_start == ' ' || *hash_start == '\t'))
            hash_start++;
        const char *hash_end = hash_start;
        while (hash_end < line_end && *hash_end != ' ' && *hash_end != '\t')
            hash_end++;
        if (hash_start == hash_end) {
            snprintf(error, error_size, "malformed environment dependency file");
            failed = 1;
            break;
        }
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            char **nn = (char **)realloc(names, ncap * sizeof(*nn));
            char **nh = (char **)realloc(hashes, ncap * sizeof(*nh));
            if (!nn || !nh) {
                if (nn) names = nn;
                if (nh) hashes = nh;
                snprintf(error, error_size, "out of memory");
                failed = 1;
                break;
            }
            names = nn;
            hashes = nh;
            cap = ncap;
        }
        size_t nlen = (size_t)(tok_end - line);
        char *name = dup_text(line, nlen);
        char current[65];
        char *name_z = dup_text(line, nlen);
        if (!name || !name_z) {
            free(name);
            free(name_z);
            snprintf(error, error_size, "out of memory");
            failed = 1;
            break;
        }
        env_dep_hash_value(env_dep_value(envs, name_z), current);
        free(name_z);
        if ((size_t)(hash_end - hash_start) != strlen(current) ||
            memcmp(hash_start, current, strlen(current)) != 0)
            *changed = 1;
        char *stored = dup_text(current, strlen(current));
        if (!stored) {
            free(name);
            snprintf(error, error_size, "out of memory");
            failed = 1;
            break;
        }
        names[count] = name;
        hashes[count] = stored;
        count++;
    }
    free(data);
    if (failed) {
        env_dep_free(names, hashes, count);
        return -1;
    }
    *names_out = names;
    *hashes_out = hashes;
    *count_out = count;
    return 0;
}

static int env_dep_seed_temp(const char *snapshot_path, const char *tmp_path,
                             char *error, size_t error_size) {
    FILE *out = fopen(tmp_path, "wb");
    if (!out) {
        snprintf(error, error_size, "cannot write '%s': %s", tmp_path,
                 strerror(errno));
        return -1;
    }
    if (cfpkg_is_regular_file(snapshot_path)) {
        char *data = NULL;
        size_t length = 0;
        char read_error[256];
        if (cfpkg_read_file(snapshot_path, &data, &length, read_error,
                            sizeof(read_error)) != 0) {
            fclose(out);
            snprintf(error, error_size, "%s", read_error);
            return -1;
        }
        const char *p = data, *end = data + length;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            const char *line_end = nl ? nl : end;
            const char *line = p;
            p = nl ? nl + 1 : end;
            while (line < line_end && (*line == ' ' || *line == '\t'))
                line++;
            const char *tok_end = line;
            while (tok_end < line_end && *tok_end != ' ' && *tok_end != '\t' &&
                   *tok_end != '\r')
                tok_end++;
            if (tok_end > line &&
                (fwrite(line, 1, (size_t)(tok_end - line), out) !=
                 (size_t)(tok_end - line) ||
                 fputc('\n', out) == EOF)) {
                free(data);
                fclose(out);
                snprintf(error, error_size, "cannot write '%s': %s", tmp_path,
                         strerror(errno));
                return -1;
            }
        }
        free(data);
    }
    if (fclose(out) != 0) {
        snprintf(error, error_size, "cannot write '%s': %s", tmp_path,
                 strerror(errno));
        return -1;
    }
    return 0;
}

static int env_dep_write_snapshot(const char *tmp_path,
                                  const char *snapshot_path,
                                  const ScriptEnvList *envs, char *error,
                                  size_t error_size) {
    char *data = NULL;
    size_t length = 0;
    char read_error[256];
    if (cfpkg_is_regular_file(tmp_path) &&
        cfpkg_read_file(tmp_path, &data, &length, read_error,
                        sizeof(read_error)) != 0) {
        snprintf(error, error_size, "%s", read_error);
        return -1;
    }
    char **names = NULL;
    size_t count = 0, cap = 0;
    int failed = 0;
    const char *p = data, *end = data ? data + length : NULL;
    while (data && p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        const char *line = p;
        p = nl ? nl + 1 : end;
        while (line < line_end && (*line == ' ' || *line == '\t'))
            line++;
        const char *tok_end = line;
        while (tok_end < line_end && *tok_end != ' ' && *tok_end != '\t' &&
               *tok_end != '\r')
            tok_end++;
        if (tok_end == line) continue;
        size_t nlen = (size_t)(tok_end - line);
        int duplicate = 0;
        for (size_t i = 0; i < count; i++)
            if (strlen(names[i]) == nlen && !memcmp(names[i], line, nlen)) {
                duplicate = 1;
                break;
            }
        if (duplicate) continue;
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            char **grown = (char **)realloc(names, ncap * sizeof(*grown));
            if (!grown) {
                snprintf(error, error_size, "out of memory");
                failed = 1;
                break;
            }
            names = grown;
            cap = ncap;
        }
        names[count] = dup_text(line, nlen);
        if (!names[count]) {
            snprintf(error, error_size, "out of memory");
            failed = 1;
            break;
        }
        count++;
    }
    free(data);
    if (failed) {
        for (size_t i = 0; i < count; i++) free(names[i]);
        free(names);
        return -1;
    }
    if (count > 1) qsort(names, count, sizeof(*names), cmp_strings);
    size_t text_cap = 64;
    for (size_t i = 0; i < count; i++) text_cap += strlen(names[i]) + 80;
    char *text = (char *)malloc(text_cap);
    if (!text) {
        for (size_t i = 0; i < count; i++) free(names[i]);
        free(names);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        char hash[65];
        env_dep_hash_value(env_dep_value(envs, names[i]), hash);
        int n = snprintf(text + used, text_cap - used, "%s %s\n", names[i],
                         hash);
        if (n < 0 || (size_t)n >= text_cap - used) {
            failed = 1;
            break;
        }
        used += (size_t)n;
    }
    if (!failed &&
        cfpkg_write_file_atomic(snapshot_path, text, used, error,
                                error_size) != 0)
        failed = 1;
    free(text);
    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
    return failed ? -1 : 0;
}


static int rust_lib_meta_valid(const char *artifact,
                               const char *package_name) {
    char *meta = fmt("%s.cfrmeta", artifact);
    if (!meta) return 0;
    char *data = NULL;
    size_t length = 0;
    char error[128];
    int ok = 0;
    if (cfpkg_read_file(meta, &data, &length, error, sizeof(error)) == 0 &&
        length >= 10 && !memcmp(data, "cfrmeta 1\n", 10)) {
        char crate[160];
        size_t n = strlen(package_name);
        if (n >= sizeof(crate)) n = sizeof(crate) - 1;
        for (size_t i = 0; i < n; i++)
            crate[i] = package_name[i] == '-' ? '_' : package_name[i];
        crate[n] = '\0';
        const char *line = strstr(data, "\ncrate ");
        if (line) {
            line += 7;
            const char *nl = strchr(line, '\n');
            size_t clen = nl ? (size_t)(nl - line) : strlen(line);
            if (clen == n && !memcmp(line, crate, n)) ok = 1;
        }
    }
    free(data);
    free(meta);
    return ok;
}

static int build_has_check_dev_options(const BuildOptions *opts) {
    return opts && (opts->unit || opts->stop_after || opts->diag_format ||
                    opts->filter_file || opts->filter_symbol ||
                    opts->max_errors > 1 || opts->recover_check ||
                    opts->trace_unit || opts->probe_unit || opts->probe_file ||
                    opts->trace_resolution || opts->no_cache);
}

static int do_build(LoadedPackage *pkg,
                    const CfPkgProfile *profile,
                    const CfPkgPackageGraph *graph,
                    const char *target_base,
                    const CfPkgTarget *target, const FeatureSet *features,
                    const BuildSpec *spec, const char *cfabric_path,
                    int check_only, int test_mode, int assume_deps_checked,
                    const BuildOptions *opts, char **artifact_out) {
    const CfPkgManifest *manifest = pkg->manifest;
    const CfPkgProvider *provider = cfpkg_provider_find(manifest->language);
    if (!provider) {
        errorf("no language provider registered for '%s'", manifest->language);
        return 1;
    }
    if (!provider->validate || !provider->build) {
        errorf("language provider '%s' is not implemented yet",
               manifest->language);
        return 1;
    }
    const char *backend = target->backend ? target->backend : "native";
    int library_object = spec->is_lib && !test_mode && !check_only;
    if (library_object && !strcmp(backend, "bare") && !strncmp(target->name, "xtensa-", 7)) {
        errorf("Xtensa supports whole-program ELF builds only");
        return 1;
    }
    if (library_object && (!provider->native_lib_object ||
                           (strcmp(backend, "native") && strcmp(backend, "bare")))) {
        /* Backends without a library artifact can still validate the graph. */
        library_object = 0;
        check_only = 1;
    }
    size_t pkg_count = 0;
    for (size_t i = 0; i < graph->node_count; i++) {
        const CfPkgManifest *m = graph->nodes[i].manifest;
        if (m->framework_count && strcmp(backend, "native")) {
            errorf("package.frameworks requires a native target");
            return 1;
        }
        pkg_count += m->pkg_config_count + m->framework_count;
    }
    if (pkg_count && strcmp(backend, "native")) {
        errorf("package.pkg-config requires a native target");
        return 1;
    }
    FeatureSet effective_features = *features;
    for (size_t n = 0; n < graph->node_count; n++) {
        const CfPkgPackageNode *node = &graph->nodes[n];
        for (size_t f = 0; f < node->feature_count; f++) {
            const char *name = node->features[f];
            int present = 0;
            for (size_t k = 0; k < effective_features.count; k++) {
                if (!strcmp(effective_features.names[k], name)) {
                    present = 1;
                    break;
                }
            }
            if (!present && effective_features.count < 256)
                effective_features.names[effective_features.count++] = name;
        }
    }
    char error[512];
    error[0] = '\0';
    if (provider->validate(manifest, test_mode || check_only, error,
                           sizeof(error)) != 0) {
        errorf("%s", error[0] ? error : "manifest validation failed");
        return 1;
    }
    const char *source_rel = spec->path;
    if (!source_rel || !cfpkg_is_regular_file(source_rel)) {
        errorf("source file '%s' not found", source_rel ? source_rel : "(none)");
        return 1;
    }
    char *target_dir = join_path(target_base, "target");
    if (!target_dir) {
        errorf("out of memory");
        return 1;
    }
    /* An executable may be runnable but unreadable. In that case rebuild
     * without trusting or publishing compiler-dependent cache entries. */
    char cfabric_id[65];
    if (cfabric_content_id(cfabric_path, cfabric_id, error, sizeof(error)) != 0) {
        cfabric_id[0] = 0;
        error[0] = 0;
    }
    ScriptCfgList build_cfgs;
    memset(&build_cfgs, 0, sizeof(build_cfgs));
    ScriptEnvList build_envs;
    memset(&build_envs, 0, sizeof(build_envs));
    if (collect_build_script_cfgs(0, pkg->workspace_root ? pkg->workspace_root : pkg->root,
                                  graph, pkg->root_checksum, profile, target, target_dir,
                                  cfabric_path, cfabric_id, &build_cfgs, &build_envs,
                                  error, sizeof(error)) != 0) {
        errorf("%s", error);
        script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
        free(target_dir);
        return 1;
    }
    /* The compiler resolves .pc files, Perl modules and Rust sysroots
     * outside the source fingerprint. Rebuild until we track those inputs. */
    const char *rust_src = getenv("CFABRIC_RUST_SRC");
    int external_inputs = !*cfabric_id || pkg_count || !strcmp(manifest->language, "cfperl") ||
                          (rust_src && *rust_src && !strcmp(manifest->language, "rust"));
    char fingerprint[65];
    if (!external_inputs && compute_build_fingerprint(pkg, profile, graph, target,
                                  &effective_features, spec, &build_cfgs,
                                  &build_envs, cfabric_path, cfabric_id, target_dir, check_only,
                                  test_mode, fingerprint, error,
                                  sizeof(error)) != 0) {
        errorf("%s", error);
        script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
        free(target_dir);
        return 1;
    }
    char target_key[256];
    if (spec->is_lib)
        snprintf(target_key, sizeof(target_key), "lib-%s", spec->name);
    else
        snprintf(target_key, sizeof(target_key), "%s", spec->name);
    const char *base_name = target_key;
    const char *subdir = test_mode ? "tests" : library_object ? "lib" :
                         !strcmp(backend, "verilog") ? "rtl" : "bin";
    size_t out_dir_len = strlen(target_dir) + strlen(target->name) +
                         strlen(profile->name) + strlen(subdir) + 16;
    char *out_dir = (char *)malloc(out_dir_len);
    char *artifact = NULL;
    if (!out_dir) {
        errorf("out of memory");
        script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
        free(target_dir);
        return 1;
    }
    snprintf(out_dir, out_dir_len, "%s/%s/%s/%s", target_dir, target->name,
             profile->name, subdir);
    if (!check_only) {
        size_t name_len = strlen(out_dir) + strlen(base_name) + 32;
        artifact = (char *)malloc(name_len);
        if (!artifact) {
            errorf("out of memory");
            script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
            free(out_dir);
            free(target_dir);
            return 1;
        }
        if (test_mode)
            snprintf(artifact, name_len, "%s/%s-test", out_dir, base_name);
        else if (library_object)
            snprintf(artifact, name_len, "%s/lib%s.o", out_dir, spec->name);
        else if (!strcmp(backend, "bare"))
            snprintf(artifact, name_len, "%s/%s.elf", out_dir, base_name);
        else if (!strcmp(backend, "wasm"))
            snprintf(artifact, name_len, "%s/%s.wasm", out_dir, base_name);
        else if (!strcmp(backend, "verilog"))
            snprintf(artifact, name_len, "%s/%s.v", out_dir, base_name);
        else
            snprintf(artifact, name_len, "%s/%s", out_dir, base_name);
    }
    const char *fp_key_mode = check_only ? "__check" : test_mode ? "__test" : "";
    if (check_only && assume_deps_checked && !strcmp(manifest->language, "rust"))
        fp_key_mode = "__check_assumed";
    size_t fp_path_len = strlen(target_dir) + strlen(target->name) +
                         strlen(profile->name) + strlen(base_name) +
                         strlen(fp_key_mode) + 64;
    char *fp_path = (char *)malloc(fp_path_len);
    if (!fp_path) {
        errorf("out of memory");
        script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
        free(out_dir);
        free(target_dir);
        free(artifact);
        return 1;
    }
    snprintf(fp_path, fp_path_len, "%s/cfg/fingerprints/%s__%s__%s%s.fp",
             target_dir, target->name, profile->name, base_name, fp_key_mode);
    int track_env_deps = !strcmp(manifest->language, "rust") && !external_inputs;
    char **env_dep_names = NULL, **env_dep_hashes = NULL;
    size_t env_dep_count = 0;
    char *env_snapshot_path = NULL, *env_tmp_path = NULL;
    int env_changed = 0;
    if (track_env_deps) {
        env_snapshot_path = fmt("%s.env", fp_path);
        env_tmp_path = fmt("%s.env.tmp", fp_path);
        if (!env_snapshot_path || !env_tmp_path ||
            env_dep_read_snapshot(env_snapshot_path, &build_envs,
                                  &env_dep_names, &env_dep_hashes,
                                  &env_dep_count, &env_changed,
                                  error, sizeof(error)) != 0) {
            errorf("%s", error[0] ? error : "out of memory");
            free(env_snapshot_path);
            free(env_tmp_path);
            free(fp_path);
            script_cfg_list_free(&build_cfgs);
            script_env_list_free(&build_envs);
            free(out_dir);
            free(target_dir);
            free(artifact);
            return 1;
        }
    }
    int cache_hit = !external_inputs && !env_changed &&
                    fingerprint_file_matches(fp_path, fingerprint);
    if (check_only && build_has_check_dev_options(opts))
        cache_hit = 0;
    if (cache_hit && !check_only && !cfpkg_is_regular_file(artifact))
        cache_hit = 0;
    if (cache_hit && !check_only && library_object &&
        !strcmp(manifest->language, "rust") &&
        !rust_lib_meta_valid(artifact, manifest->name))
        cache_hit = 0;
    if (cache_hit) {
        fprintf(stderr, "       Fresh %s v%s (%s)\n", manifest->name,
                manifest->version, profile->name);
        env_dep_free(env_dep_names, env_dep_hashes, env_dep_count);
        free(env_snapshot_path);
        free(env_tmp_path);
        free(fp_path);
        script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
        free(out_dir);
        free(target_dir);
        if (artifact_out) *artifact_out = artifact;
        else free(artifact);
        return 0;
    }

    if (!check_only && cfpkg_mkdir_p(out_dir, error, sizeof(error)) != 0) {
        errorf("%s", error);
        env_dep_free(env_dep_names, env_dep_hashes, env_dep_count);
        free(env_snapshot_path);
        free(env_tmp_path);
        free(fp_path);
        script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
        free(out_dir);
        free(target_dir);
        free(artifact);
        return 1;
    }
    /* A failed rebuild may overwrite the previous artifact. Never leave its
     * old fingerprint valid if compilation does not complete successfully. */
    unlink(fp_path);
    fprintf(stderr, "%s %s v%s (%s)\n", check_only ? "    Checking"
                                                    : "   Compiling",
            manifest->name, manifest->version, profile->name);
    CfPkgBuildRequest request;
    memset(&request, 0, sizeof(request));
    request.manifest = manifest;
    request.profile = profile;
    request.graph = graph;
    request.features = effective_features.names;
    request.feature_count = effective_features.count;
    request.target = target;
    request.cfabric_path = cfabric_path;
    request.cfabric_hash = *cfabric_id ? cfabric_id : NULL;
    request.target_dir = target_dir;
    request.output_path = artifact;
    request.build_kind = spec->is_lib ? "lib" : "bin";
    request.build_name = spec->name;
    request.build_path = spec->path;
    request.extra_cfgs = (const char *const *)build_cfgs.items;
    request.extra_cfg_crates = (const char *const *)build_cfgs.crates;
    request.extra_cfg_count = build_cfgs.count;
    request.env_names = (const char *const *)build_envs.names;
    request.env_values = (const char *const *)build_envs.values;
    request.env_crates = (const char *const *)build_envs.crates;
    request.env_count = build_envs.count;
    request.env_dep_names = (const char *const *)env_dep_names;
    request.env_dep_hashes = (const char *const *)env_dep_hashes;
    request.env_dep_count = env_dep_count;
    request.rust_env_depfile = env_tmp_path;
    request.check_only = check_only;
    request.test_mode = test_mode;
    if (opts) {
        request.check_stop_after = opts->stop_after;
        request.diag_format = opts->diag_format;
        request.filter_file = opts->filter_file;
        request.filter_unit = opts->unit;
        request.filter_symbol = opts->filter_symbol;
        request.max_errors = opts->max_errors;
        request.recover_check = opts->recover_check;
        request.trace_unit = opts->trace_unit;
        request.probe_unit = opts->probe_unit;
        request.probe_file = opts->probe_file;
        request.trace_resolution = opts->trace_resolution;
        request.check_no_cache = opts->no_cache;
        request.jobs = opts->jobs;
    }
    { const char *we = getenv("CFPKG_WATCH"); request.watch = spec->watch || (we && *we && strcmp(we, "0") != 0); }
    char *rust_status_path = NULL;
    char **trusted_names = NULL;
    size_t trusted_count = 0;
    char (*check_node_hashes)[65] = NULL;
    char (*object_node_hashes)[65] = NULL;
    const char **object_node_hash_ptrs = NULL;
    char check_cfg_sig[65];
    memset(check_cfg_sig, 0, sizeof(check_cfg_sig));
    if (!check_only && *cfabric_id && !strcmp(manifest->language, "rust") &&
        !cfpkg_cache_disabled() && graph->node_count > 0) {
        char cache_error[256];
        cache_error[0] = '\0';
        object_node_hashes = (char (*)[65])calloc(
            graph->node_count, sizeof(*object_node_hashes));
        object_node_hash_ptrs = (const char **)calloc(
            graph->node_count, sizeof(*object_node_hash_ptrs));
        if (object_node_hashes && object_node_hash_ptrs &&
            compute_all_node_hashes(graph, object_node_hashes, cache_error,
                                    sizeof(cache_error)) == 0) {
            for (size_t ni = 0; ni < graph->node_count; ni++)
                object_node_hash_ptrs[ni] = object_node_hashes[ni];
            request.node_hashes = object_node_hash_ptrs;
        }
    }
    if (check_only && *cfabric_id && !strcmp(manifest->language, "rust") &&
        !cfpkg_cache_disabled()) {
        int dev_options = build_has_check_dev_options(opts);
        char cache_error[256];
        cache_error[0] = '\0';
        check_node_hashes = (char (*)[65])calloc(
            graph->node_count ? graph->node_count : 1, sizeof(*check_node_hashes));
        if (check_node_hashes &&
            compute_all_node_hashes(graph, check_node_hashes, cache_error,
                                    sizeof(cache_error)) == 0 &&
            hash_check_cfg(&request, &effective_features, check_cfg_sig,
                           cache_error, sizeof(cache_error)) == 0) {
            /* Development/filter checks may still reuse completed dependency
             * checks, but must never write a filtered result as a full check. */
            if (collect_trusted_crates(graph, check_node_hashes, check_cfg_sig,
                                       cfabric_id, assume_deps_checked, opts,
                                       &trusted_names, &trusted_count,
                                       cache_error, sizeof(cache_error)) == 0 &&
                trusted_count > 0) {
                request.trusted_crates = (const char *const *)trusted_names;
                request.trusted_crate_count = trusted_count;
            }
            if (!dev_options) {
                rust_status_path = join_path(target_dir,
                                             "cfg/rust-check-status.txt");
                if (rust_status_path)
                    request.check_status_path = rust_status_path;
            }
        }
    }
    if (env_tmp_path) {
        char *fp_parent = fmt("%s/cfg/fingerprints", target_dir);
        int mk = fp_parent ? cfpkg_mkdir_p(fp_parent, error, sizeof(error)) : -1;
        if (!fp_parent) snprintf(error, sizeof(error), "out of memory");
        free(fp_parent);
        if (mk != 0 ||
            env_dep_seed_temp(env_snapshot_path, env_tmp_path, error,
                              sizeof(error)) != 0) {
        errorf("%s", error);
        env_dep_free(env_dep_names, env_dep_hashes, env_dep_count);
        free(env_snapshot_path);
        free(env_tmp_path);
        free(rust_status_path);
        for (size_t ti = 0; ti < trusted_count; ti++) free(trusted_names[ti]);
        free(trusted_names);
        free(check_node_hashes);
        free(object_node_hashes);
        free(object_node_hash_ptrs);
        free(fp_path);
        script_cfg_list_free(&build_cfgs);
        script_env_list_free(&build_envs);
        free(out_dir);
        free(target_dir);
        free(artifact);
        return 1;
        }
    }
    char *failure_path = NULL;
    if (*cfabric_id && !external_inputs && !cfpkg_cache_disabled() &&
        !strcmp(manifest->language, "rust")) {
        CfPkgSha256 fctx;
        cfpkg_sha256_init(&fctx);
        fp_kv(&fctx, "format", "cfpkg-rust-failure-v1");
        fp_kv(&fctx, "fingerprint", fingerprint);
        fp_kv(&fctx, "stop", opts && opts->stop_after ? opts->stop_after : "");
        fp_kv(&fctx, "diag", opts && opts->diag_format ? opts->diag_format : "");
        fp_kv(&fctx, "file", opts && opts->filter_file ? opts->filter_file : "");
        fp_kv(&fctx, "unit", opts && opts->unit ? opts->unit : "");
        fp_kv(&fctx, "symbol", opts && opts->filter_symbol ? opts->filter_symbol : "");
        fp_kv(&fctx, "trace", opts && opts->trace_unit ? opts->trace_unit : "");
        fp_kv(&fctx, "probe", opts && opts->probe_unit ? opts->probe_unit : "");
        fp_kv(&fctx, "probefile", opts && opts->probe_file ? opts->probe_file : "");
        fp_kv(&fctx, "maxerr", opts && opts->max_errors > 0 ? "1" : "0");
        if (opts && opts->max_errors > 0) {
            char me[32];
            snprintf(me, sizeof(me), "%d", opts->max_errors);
            fp_kv(&fctx, "maxerr_n", me);
        }
        fp_kv(&fctx, "recover", opts && opts->recover_check ? "1" : "0");
        fp_kv(&fctx, "resolution", opts && opts->trace_resolution ? "1" : "0");
        fp_kv(&fctx, "checkcfg", check_only ? check_cfg_sig : "");
        for (size_t ti = 0; ti < trusted_count; ti++)
            fp_kv(&fctx, "trusted", trusted_names[ti]);
        unsigned char digest[32];
        cfpkg_sha256_final(&fctx, digest);
        char fkey[65];
        cfpkg_sha256_hex(digest, fkey);
        char *fdir = fmt("%s/cfg/failures", target_dir);
        char mkd_error[128];
        mkd_error[0] = '\0';
        if (fdir && cfpkg_mkdir_p(fdir, mkd_error, sizeof(mkd_error)) == 0)
            failure_path = fmt("%s/%s.fail", fdir, fkey);
        free(fdir);
        request.failure_cache_path = failure_path;
        request.cache_success_result = check_only && opts &&
            build_has_check_dev_options(opts);
    }
    int status = build_with_packages(provider, &request, pkg_count, error, sizeof(error));
    free(failure_path);
    if (check_only && rust_status_path && check_node_hashes) {
        char cache_error[256];
        cache_error[0] = '\0';
        if (update_check_cache_from_status(
                graph, check_node_hashes, check_cfg_sig, cfabric_id,
                rust_status_path, cache_error, sizeof(cache_error)) != 0 &&
            cache_error[0])
            fprintf(stderr, "cfpkg: warning: cannot update check cache: %s\n",
                    cache_error);
    }
    free(rust_status_path);
    for (size_t ti = 0; ti < trusted_count; ti++) free(trusted_names[ti]);
    free(trusted_names);
    free(check_node_hashes);
    free(object_node_hashes);
    free(object_node_hash_ptrs);
    if (status != 0) {
        if (error[0]) errorf("%s", error);
        if (env_tmp_path) unlink(env_tmp_path);
        env_dep_free(env_dep_names, env_dep_hashes, env_dep_count);
        free(env_snapshot_path);
        free(env_tmp_path);
        free(fp_path);
        script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
        free(out_dir);
        free(target_dir);
        free(artifact);
        return status;
    }
    int env_snapshot_ok = 1;
    if (env_tmp_path) {
        char env_error[256];
        env_error[0] = '\0';
        if (env_dep_write_snapshot(env_tmp_path, env_snapshot_path,
                                   &build_envs, env_error,
                                   sizeof(env_error)) != 0) {
            fprintf(stderr,
                    "cfpkg: warning: cannot write environment dependency file: %s\n",
                    env_error[0] ? env_error : "unknown error");
            env_snapshot_ok = 0;
        }
        unlink(env_tmp_path);
    }
    env_dep_free(env_dep_names, env_dep_hashes, env_dep_count);
    free(env_snapshot_path);
    free(env_tmp_path);
    size_t fp_dir_len = strlen(target_dir) + 32;
    char *fp_dir = (external_inputs || !env_snapshot_ok ||
                    (check_only && build_has_check_dev_options(opts)))
                       ? NULL : (char *)malloc(fp_dir_len);
    if (fp_dir) {
        snprintf(fp_dir, fp_dir_len, "%s/cfg/fingerprints", target_dir);
        if (cfpkg_mkdir_p(fp_dir, error, sizeof(error)) == 0) {
            char fp_content[66];
            snprintf(fp_content, sizeof(fp_content), "%s\n", fingerprint);
            if (cfpkg_write_file(fp_path, fp_content, strlen(fp_content),
                                 error, sizeof(error)) != 0)
                fprintf(stderr,
                        "cfpkg: warning: cannot write build fingerprint: %s\n",
                        error);
        }
        free(fp_dir);
    }
    free(fp_path);
    script_cfg_list_free(&build_cfgs);
    script_env_list_free(&build_envs);
    free(out_dir);
    free(target_dir);
    if (artifact_out)
        *artifact_out = artifact;
    else
        free(artifact);
    return 0;
}

static int resolve_target_selection(const CfPkgManifest *manifest,
                                    const BuildOptions *opts,
                                    const CfPkgBinary **out_bin,
                                    int *out_lib, char *error,
                                    size_t error_size) {
    *out_bin = NULL;
    *out_lib = 0;
    if (opts->lib_requested) {
        if (!manifest->has_lib) {
            snprintf(error, error_size,
                     "package '%s' has no library target", manifest->name);
            return -1;
        }
        *out_lib = 1;
        return 0;
    }
    if (opts->bin) {
        for (size_t i = 0; i < manifest->bin_count; i++) {
            if (!strcmp(manifest->bins[i].name, opts->bin)) {
                *out_bin = &manifest->bins[i];
                return 0;
            }
        }
        snprintf(error, error_size,
                 "unknown binary target '%s' in package '%s'",
                 opts->bin, manifest->name);
        return -1;
    }
    return 0;
}

static int ensure_target_graph(LoadedPackage *pkg, const BuildSpec *spec,
                               int include_dev, const FeatureSet *features) {
    reset_package_graph(pkg);
    char key[65];
    int have_key = 0;
    char cache_error[256];
    cache_error[0] = '\0';
    char *cache_file = NULL;
    /* A single local node is cheaper to construct than to hash, load and
     * deserialize. Keep the resolved graph cache for dependency trees. */
    if ((pkg->manifest->dependency_count || (include_dev && pkg->manifest->dev_dependency_count)) &&
        !cfpkg_cache_disabled() &&
        compute_target_graph_cache_key(pkg, spec, include_dev, features, key,
                                       cache_error, sizeof(cache_error)) == 0) {
        have_key = 1;
        char filename[96];
        snprintf(filename, sizeof(filename), "%s.graph", key);
        cache_file = cfpkg_cache_path("graphs", filename, cache_error,
                                      sizeof(cache_error));
        if (cache_file) {
            int loaded = load_graph_cache(cache_file, &pkg->graph_storage,
                                          &pkg->graph, cache_error,
                                          sizeof(cache_error));
            if (loaded > 0) {
                free(cache_file);
                return 0;
            }
            if (loaded < 0) {
                errorf("%s", cache_error[0] ? cache_error : "cannot load graph cache");
                free(cache_file);
                return 1;
            }
        }
    }
    int status = build_package_graph(pkg, include_dev, spec->is_lib,
                                     spec->is_lib ? NULL : spec->name,
                                     spec->is_lib ? NULL : spec->path,
                                     &features->activation, 0);
    if (status == 0 && have_key) {
        if (!cache_file) {
            char filename[96];
            snprintf(filename, sizeof(filename), "%s.graph", key);
            cache_file = cfpkg_cache_path("graphs", filename, cache_error,
                                          sizeof(cache_error));
        }
        if (cache_file) {
            char save_error[256];
            save_error[0] = '\0';
            (void)save_graph_cache(cache_file, &pkg->graph, save_error,
                                   sizeof(save_error));
        }
    }
    free(cache_file);
    return status;
}

static int external_toolchain(const CfPkgManifest *manifest);

static int load_build_package(LoadedPackage *pkg, int allow_cargo) {
    if (load_package(pkg) != 0) return 1;
    /* Cargo resolves its own workspace and lockfile, including target-only
     * dependencies unavailable to the native provider. */
    if (external_toolchain(pkg->manifest) || (allow_cargo && pkg->manifest->use_cargo))
        return 0;
    char error[512];
    if (build_lock_graph(pkg, 1) != 0) {
        free_loaded(pkg);
        return 1;
    }
    if (update_lockfile_for_package(pkg, error, sizeof(error)) != 0) {
        errorf("cannot write cfpkg.lock: %s", error);
        free_loaded(pkg);
        return 1;
    }
    reset_package_graph(pkg);
    return 0;
}

static int prepare_build(const BuildOptions *opts, const char *argv0,
                         LoadedPackage *pkg, CfPkgProfile *profile,
                         const CfPkgTarget **target_out, FeatureSet *features,
                         char **cfabric_path) {
    char error[512];
    const char *profile_name =
        opts->profile ? opts->profile : (opts->release ? "release" : "dev");
    if (resolve_profile(pkg->manifest, profile_name, profile, error,
                        sizeof(error)) != 0) {
        errorf("%s", error);
        free_loaded(pkg);
        return 1;
    }
    const char *target_name = opts->target ? opts->target : "host";
    const CfPkgTarget *target =
        resolve_target(pkg->manifest, target_name, error, sizeof(error));
    if (!target) {
        errorf("%s", error);
        free_loaded(pkg);
        return 2;
    }
    if (build_feature_set(pkg->manifest, opts, features, error,
                          sizeof(error)) != 0) {
        errorf("%s", error);
        free_loaded(pkg);
        return 1;
    }
    *cfabric_path = cfpkg_find_cfabric(opts->cfabric, argv0, error,
                                       sizeof(error));
    if (!*cfabric_path) {
        errorf("%s", error);
        free_loaded(pkg);
        return 1;
    }
    *target_out = target;
    return 0;
}

/* ------------------------------------------------------------------ */
/* build / run / check / test / clean                                  */
/* ------------------------------------------------------------------ */

static int single_build(const BuildOptions *opts, const char *argv0,
                        LoadedPackage pkg) {
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    const CfPkgBinary *selected_bin = NULL;
    int selected_lib = 0;
    char selection_error[256];
    if (resolve_target_selection(pkg.manifest, opts, &selected_bin,
                                 &selected_lib, selection_error,
                                 sizeof(selection_error)) != 0) {
        errorf("%s", selection_error);
        status = 1;
    } else if (selected_bin || selected_lib || !pkg.manifest->bin_count) {
        BuildSpec spec = selected_bin
            ? (BuildSpec){0, selected_bin->name, selected_bin->path, opts->watch}
            : (BuildSpec){1, pkg.manifest->lib_name, pkg.manifest->lib_path, opts->watch};
        if (ensure_target_graph(&pkg, &spec, 0, &features) != 0) {
            status = 1;
        } else {
            status = do_build(&pkg, &profile, &pkg.graph,
                              pkg.target_base, target, &features, &spec,
                              cfabric_path, 0, 0, opts->assume_deps_checked, opts, NULL);
        }
    } else {
        status = 0;
        for (size_t i = 0; i < pkg.manifest->bin_count; i++) {
            BuildSpec spec = {0, pkg.manifest->bins[i].name,
                              pkg.manifest->bins[i].path, opts->watch};
            if (ensure_target_graph(&pkg, &spec, 0, &features) != 0) {
                status = 1;
                break;
            }
            status = do_build(&pkg, &profile, &pkg.graph,
                              pkg.target_base, target, &features, &spec,
                              cfabric_path, 0, 0, opts->assume_deps_checked, opts, NULL);
            if (status != 0) break;
        }
    }
    free(cfabric_path);
    free_loaded(&pkg);
    return status;
}

static char *write_wasm_runner(const char *target_base, char *error,
                               size_t error_size) {
    static const char script[] =
        "const fs = require('fs');\n"
        "const wasmPath = process.argv[2];\n"
        "let inst = null;\n"
        "let mem = null;\n"
        "function bytes() { if (!mem) mem = new Uint8Array(inst.exports.memory.buffer); return mem; }\n"
        "function cstr(ptr) {\n"
        "  const p = Number(ptr);\n"
        "  if (p <= 0) return '(null)';\n"
        "  const b = bytes(); let out = ''; let i = p;\n"
        "  while (i < b.length && b[i] !== 0) out += String.fromCharCode(b[i++]);\n"
        "  return out;\n"
        "}\n"
        "let stdout = '';\n"
        "function emit(s) { stdout += s; }\n"
        "function fmtPrintf(fmtPtr, args) {\n"
        "  const fmt = cstr(fmtPtr); let out = ''; let ai = 0;\n"
        "  for (let i = 0; i < fmt.length; i++) {\n"
        "    const ch = fmt[i];\n"
        "    if (ch !== '%') { out += ch; continue; }\n"
        "    i++; if (i >= fmt.length) break;\n"
        "    if (fmt[i] === '%') { out += '%'; continue; }\n"
        "    let left = false;\n"
        "    if (fmt[i] === '-') { left = true; i++; }\n"
        "    let width = 0;\n"
        "    while (i < fmt.length && fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt.charCodeAt(i) - 48); i++; }\n"
        "    let prec = -1;\n"
        "    if (fmt[i] === '.') { i++; prec = 0; while (i < fmt.length && fmt[i] >= '0' && fmt[i] <= '9') { prec = prec * 10 + (fmt.charCodeAt(i) - 48); i++; } }\n"
        "    let len = 0;\n"
        "    while (i < fmt.length && 'lhz'.includes(fmt[i])) { if (fmt[i] === 'l') len++; i++; }\n"
        "    const spec = fmt[i];\n"
        "    const val = args[ai++]; let text = '';\n"
        "    if (spec === 's') { let s = cstr(val); if (prec >= 0 && s.length > prec) s = s.slice(0, prec); text = s; }\n"
        "    else if (spec === 'c') { const code = Number(BigInt.asUintN(32, BigInt(val))) & 0xff; text = String.fromCharCode(code); }\n"
        "    else if (spec === 'd' || spec === 'i') { text = BigInt.asIntN(len >= 2 ? 64 : 32, BigInt(val)).toString(); }\n"
        "    else if (spec === 'u') { text = BigInt.asUintN(len >= 2 ? 64 : 32, BigInt(val)).toString(); }\n"
        "    else if (spec === 'x' || spec === 'X') { let h = BigInt.asUintN(len >= 2 ? 64 : 32, BigInt(val)).toString(16); if (spec === 'X') h = h.toUpperCase(); text = h; }\n"
        "    else if (spec === 'p') { text = '0x' + BigInt.asUintN(32, BigInt(val)).toString(16); }\n"
        "    else if (spec === 'f' || spec === 'g' || spec === 'e') { const n = Number(val); text = spec === 'f' ? n.toFixed(prec >= 0 ? prec : 6) : String(n); }\n"
        "    else { text = String(val); }\n"
        "    while (text.length < width) text = left ? text + ' ' : ' ' + text;\n"
        "    out += text;\n"
        "  }\n"
        "  emit(out); return BigInt(out.length);\n"
        "}\n"
        "const imports = { env: {\n"
        "  printf(ptr, ...args) { return fmtPrintf(ptr, args); },\n"
        "  putchar(c) { emit(String.fromCharCode(Number(c) & 0xff)); return BigInt(c); },\n"
        "  puts(ptr) { emit(cstr(ptr) + '\\n'); return 0n; },\n"
        "  fflush() { return 0n; },\n"
        "  setjmp() { return 0; },\n"
        "  cf_panic_register() { return 0; },\n"
        "  cf_panic_unregister() { return 0; },\n"
        "  cf_rust_panic() { throw new Error('cf_rust_panic'); }\n"
        "} };\n"
        "const mod = new WebAssembly.Module(fs.readFileSync(wasmPath));\n"
        "inst = new WebAssembly.Instance(mod, imports);\n"
        "let rc = 0;\n"
        "if (inst.exports.main) rc = inst.exports.main();\n"
        "process.stdout.write(stdout);\n"
        "process.exit(Number(rc || 0) & 0xff);\n";
    char *cfg_dir = join_path(target_base, "target/cfg");
    if (!cfg_dir) {
        snprintf(error, error_size, "out of memory");
        return NULL;
    }
    if (cfpkg_mkdir_p(cfg_dir, error, error_size) != 0) {
        free(cfg_dir);
        return NULL;
    }
    char *runner_path = join_path(cfg_dir, "wasm-runner.js");
    free(cfg_dir);
    if (!runner_path) {
        snprintf(error, error_size, "out of memory");
        return NULL;
    }
    if (cfpkg_write_file(runner_path, script, strlen(script), error,
                         error_size) != 0) {
        free(runner_path);
        return NULL;
    }
    return runner_path;
}

static int single_run(int argc, char **argv, const BuildOptions *opts,
                      const char *argv0, LoadedPackage pkg) {
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    const CfPkgBinary *selected_bin = NULL;
    int selected_lib = 0;
    char selection_error[256];
    if (resolve_target_selection(pkg.manifest, opts, &selected_bin,
                                 &selected_lib, selection_error,
                                 sizeof(selection_error)) != 0) {
        errorf("%s", selection_error);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    if (selected_lib || !pkg.manifest->bin_count) {
        errorf("cannot run a library target");
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    const CfPkgBinary *chosen_bin = selected_bin;
    if (!chosen_bin) {
        if (pkg.manifest->bin_count > 1) {
            errorf("package '%s' has multiple binary targets; use --bin <name>",
                   pkg.manifest->name);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        chosen_bin = &pkg.manifest->bins[0];
    }
    BuildSpec run_spec = {0, chosen_bin->name, chosen_bin->path, opts->watch};
    char *artifact = NULL;
    if (ensure_target_graph(&pkg, &run_spec, 0, &features) != 0) {
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    /* Hosted Wren is explicitly a compiler-owned direct runner, not an
     * executable-producing frontend. Never create a pretend artifact. */
    if (!strcmp(pkg.manifest->language, "wrenvm")) {
        if (pkg.graph.node_count != 1 || strcmp(target->backend, "native") || target->runner_count || features.count) {
            errorf("wrenvm requires a single native package without an artifact runner");
            status = 1;
        } else {
            size_t program_args = (size_t)(argc - opts->arg_start);
            char **args = calloc(4 + profile.flag_count + target->flag_count + program_args, sizeof(*args));
            if (!args) { errorf("out of memory"); status = 1; }
            else {
                size_t n = 0;
                args[n++] = cfabric_path;
                args[n++] = "--lang=wrenvm";
                for (size_t i = 0; i < profile.flag_count; i++) args[n++] = profile.flags[i];
                for (size_t i = 0; i < target->flag_count; i++) args[n++] = target->flags[i];
                args[n++] = chosen_bin->path;
                for (size_t i = 0; i < program_args; i++) args[n++] = argv[opts->arg_start + i];
                status = cfpkg_run_process(args);
                free(args);
            }
        }
        free(cfabric_path);
        free_loaded(&pkg);
        return status < 0 ? 1 : status;
    }
    status = do_build(&pkg, &profile, &pkg.graph, pkg.target_base,
                      target, &features, &run_spec, cfabric_path, 0, 0, opts->assume_deps_checked, opts,
                      &artifact);
    if (status != 0) {
        free(cfabric_path);
        free_loaded(&pkg);
        return status;
    }

    int program_argc = argc - opts->arg_start;
    char **run_argv = NULL;
    const char *backend = target->backend ? target->backend : "native";
    if (target->runner_count > 0) {
        run_argv = (char **)calloc((size_t)target->runner_count +
                                       (size_t)program_argc + 2,
                                   sizeof(*run_argv));
        if (!run_argv) {
            errorf("out of memory");
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        char **expanded_args = (char **)calloc(target->runner_count,
                                               sizeof(*expanded_args));
        if (!expanded_args) {
            errorf("out of memory");
            free(run_argv);
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        size_t expanded_count = 0;
        int used = 0;
        int inserted = 0;
        for (size_t i = 0; i < target->runner_count; i++) {
            const char *arg = target->runner[i];
            const char *ph = strstr(arg, "{artifact}");
            if (!ph) {
                run_argv[used++] = (char *)arg;
                continue;
            }
            size_t prefix = (size_t)(ph - arg);
            size_t suffix = strlen(ph + 10);
            char *expanded = (char *)malloc(prefix + strlen(artifact) +
                                            suffix + 1);
            if (!expanded) {
                errorf("out of memory");
                for (size_t k = 0; k < expanded_count; k++)
                    free(expanded_args[k]);
                free(expanded_args);
                free(run_argv);
                free(artifact);
                free(cfabric_path);
                free_loaded(&pkg);
                return 1;
            }
            memcpy(expanded, arg, prefix);
            strcpy(expanded + prefix, artifact);
            strcpy(expanded + prefix + strlen(artifact), ph + 10);
            expanded_args[expanded_count++] = expanded;
            run_argv[used++] = expanded;
            inserted = 1;
        }
        if (!inserted) run_argv[used++] = artifact;
        for (int i = 0; i < program_argc; i++)
            run_argv[used++] = argv[opts->arg_start + i];
        run_argv[used] = NULL;
        status = cfpkg_run_process(run_argv);
        for (size_t k = 0; k < expanded_count; k++) free(expanded_args[k]);
        free(expanded_args);
        free(run_argv);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return status;
    }
    if (!strcmp(backend, "wasm")) {
        char error[512];
        char *runner_path = write_wasm_runner(pkg.target_base, error, sizeof(error));
        if (!runner_path) {
            errorf("%s", error);
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        run_argv = (char **)calloc((size_t)program_argc + 4, sizeof(*run_argv));
        if (!run_argv) {
            errorf("out of memory");
            free(runner_path);
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            return 1;
        }
        run_argv[0] = (char *)"node";
        run_argv[1] = runner_path;
        run_argv[2] = artifact;
        for (int i = 0; i < program_argc; i++)
            run_argv[3 + i] = argv[opts->arg_start + i];
        status = cfpkg_run_process(run_argv);
        free(runner_path);
        free(run_argv);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return status;
    }
    if (!strcmp(backend, "bare")) {
        errorf("target '%s' needs a device or emulator runner", target->name);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    if (!strcmp(backend, "verilog")) {
        errorf("target '%s' produces Verilog RTL and cannot be run directly",
               target->name);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    run_argv = (char **)calloc((size_t)program_argc + 2, sizeof(*run_argv));
    if (!run_argv) {
        errorf("out of memory");
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    run_argv[0] = artifact;
    for (int i = 0; i < program_argc; i++)
        run_argv[i + 1] = argv[opts->arg_start + i];
    run_argv[program_argc + 1] = NULL;
    status = cfpkg_run_process(run_argv);
    free(run_argv);
    free(artifact);
    free(cfabric_path);
    free_loaded(&pkg);
    return status;
}

static int single_check(const BuildOptions *opts, const char *argv0,
                        LoadedPackage pkg) {
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    const CfPkgBinary *selected_bin = NULL;
    int selected_lib = 0;
    char selection_error[256];
    if (resolve_target_selection(pkg.manifest, opts, &selected_bin,
                                 &selected_lib, selection_error,
                                 sizeof(selection_error)) != 0) {
        errorf("%s", selection_error);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    BuildSpec *specs = (BuildSpec *)calloc(
        pkg.manifest->bin_count + 1, sizeof(*specs));
    if (!specs) {
        errorf("out of memory");
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    size_t spec_count = 0;
    if (selected_bin) {
        specs[spec_count].is_lib = 0;
        specs[spec_count].name = selected_bin->name;
        specs[spec_count].path = selected_bin->path;
        spec_count++;
    } else if (selected_lib) {
        specs[spec_count].is_lib = 1;
        specs[spec_count].name = pkg.manifest->lib_name;
        specs[spec_count].path = pkg.manifest->lib_path;
        spec_count++;
    } else {
        if (pkg.manifest->has_lib) {
            specs[spec_count].is_lib = 1;
            specs[spec_count].name = pkg.manifest->lib_name;
            specs[spec_count].path = pkg.manifest->lib_path;
            spec_count++;
        }
        for (size_t i = 0; i < pkg.manifest->bin_count; i++) {
            specs[spec_count].is_lib = 0;
            specs[spec_count].name = pkg.manifest->bins[i].name;
            specs[spec_count].path = pkg.manifest->bins[i].path;
            spec_count++;
        }
    }
    status = 0;
    for (size_t i = 0; i < spec_count; i++) {
        if (ensure_target_graph(&pkg, &specs[i], 0, &features) != 0) {
            status = 1;
            break;
        }
        status = do_build(&pkg, &profile, &pkg.graph,
                          pkg.target_base, target, &features, &specs[i],
                          cfabric_path, 1, 0, opts->assume_deps_checked, opts, NULL);
        if (status != 0) break;
    }
    free(specs);
    free(cfabric_path);
    free_loaded(&pkg);
    return status;
}

static int test_name_matches(const char *name, const char *pattern) {
    if (!pattern || !*pattern) return 1;
    const char *short_name = name;
    const char *sep = strrchr(name, ':');
    if (sep && sep > name && sep[-1] == ':' && sep[1]) short_name = sep + 1;
    if (strchr(pattern, '*') || strchr(pattern, '?'))
        return wildcard_match(pattern, name) ||
               wildcard_match(pattern, short_name);
    return strstr(name, pattern) != NULL ||
           strstr(short_name, pattern) != NULL;
}

typedef struct {
    char *name;
    int expect_panic;
} CfPkgTestItem;

static void finish_test_result(const char *name, int expect_panic, int rc,
                                const char *out, const char *err,
                                size_t *passed_total, size_t *failed_total) {
    /* A panic exits with a positive non-signal status (the Rust runtime
     * exits 1).  A crash (SIGSEGV = 128+11) must not satisfy
     * #[should_panic]. */
    int panicked = rc > 0 && rc < 128;
    int ok = expect_panic ? panicked : (rc == 0);
    if (ok) {
        printf("test %s ... ok%s\n", name,
               expect_panic ? " - should panic" : "");
        (*passed_total)++;
    } else if (expect_panic) {
        printf("test %s ... FAILED (exit %d, expected panic)\n", name, rc);
        (*failed_total)++;
    } else {
        printf("test %s ... FAILED (exit %d)\n", name, rc);
        (*failed_total)++;
    }
    if (!ok) {
        if (out && *out) {
            fputs(out, stdout);
            if (out[strlen(out) - 1] != '\n') fputc('\n', stdout);
        }
        if (err && *err) {
            fputs(err, stderr);
            if (err[strlen(err) - 1] != '\n') fputc('\n', stderr);
        }
    }
    fflush(stdout);
    fflush(stderr);
}

#ifndef _WIN32
typedef struct {
    pid_t pid;
    size_t item;
    FILE *out;
    FILE *err;
} CfPkgTestJob;

static char *read_tmp_stream(FILE *f) {
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) return NULL;
    long size = ftell(f);
    if (size < 0) return NULL;
    rewind(f);
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) return NULL;
    size_t got = fread(buf, 1, (size_t)size, f);
    buf[got] = '\0';
    return buf;
}
#endif

static int run_test_artifact(char *artifact, const BuildOptions *opts,
                             const char *package_name,
                             size_t *passed_total, size_t *failed_total) {
    char *list_argv[] = {artifact, (char *)"--list", NULL};
    char *listing = NULL;
    size_t listing_len = 0;
    int status = cfpkg_run_capture(list_argv, &listing, &listing_len);
    if (status != 0) {
        errorf("test binary failed to list tests (exit %d)", status);
        free(listing);
        free(artifact);
        return 1;
    }
    DirList names = {0};
    char *cursor = listing;
    while (cursor && *cursor) {
        char *line = cursor;
        char *nl = strchr(cursor, '\n');
        if (nl) {
            *nl = '\0';
            cursor = nl + 1;
        } else {
            cursor = NULL;
        }
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' '))
            line[--len] = '\0';
        if (!len) continue;
        if (dirlist_append(&names, line)) {
            errorf("out of memory");
            dirlist_free(&names);
            free(listing);
            free(artifact);
            return 1;
        }
    }
    free(listing);
    dirlist_sort(&names);

    if (opts->test_list) {
        for (size_t i = 0; i < names.count; i++) {
            char *name = names.items[i];
            size_t nlen = strlen(name);
            static const char sp_suf[] = " [should_panic]";
            size_t sp_len = sizeof(sp_suf) - 1;
            if (nlen > sp_len && !strcmp(name + nlen - sp_len, sp_suf))
                name[nlen - sp_len] = '\0';
            if (test_name_matches(name, opts->test_pattern)) {
                size_t plen = strlen(package_name);
                if (!strncmp(name, package_name, plen) &&
                    name[plen] == ':' && name[plen + 1] == ':')
                    printf("%s\n", name);
                else
                    printf("%s::%s\n", package_name, name);
            }
        }
        dirlist_free(&names);
        free(artifact);
        return 0;
    }
    if (opts->test_no_run) {
        dirlist_free(&names);
        free(artifact);
        return 0;
    }

    CfPkgTestItem *items = (CfPkgTestItem *)calloc(
        names.count ? names.count : 1, sizeof(*items));
    if (!items) {
        errorf("out of memory");
        dirlist_free(&names);
        free(artifact);
        return 1;
    }
    size_t selected = 0;
    for (size_t i = 0; i < names.count; i++) {
        char *name = names.items[i];
        size_t nlen = strlen(name);
        static const char sp_suf[] = " [should_panic]";
        size_t sp_len = sizeof(sp_suf) - 1;
        int expect_panic = 0;
        if (nlen > sp_len && !strcmp(name + nlen - sp_len, sp_suf)) {
            name[nlen - sp_len] = '\0';
            expect_panic = 1;
        }
        if (!test_name_matches(name, opts->test_pattern)) continue;
        items[selected].name = name;
        items[selected].expect_panic = expect_panic;
        selected++;
    }
    printf("running %zu test%s\n", selected, selected == 1 ? "" : "s");
#ifndef _WIN32
    int jobs = opts->jobs;
    if (jobs == 0) {
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        jobs = cpus > 0 ? (int)cpus : 1;
    }
    if (jobs > 64) jobs = 64;
    if (jobs > 1 && selected > 1) {
        CfPkgTestJob *running = (CfPkgTestJob *)calloc((size_t)jobs,
                                                       sizeof(*running));
        if (running) {
            size_t next = 0, finished = 0;
            int active = 0;
            int parallel_ok = 1;
            while (finished < selected &&
                   (active > 0 || (parallel_ok && next < selected))) {
                while (parallel_ok && next < selected && active < jobs) {
                    size_t slot = (size_t)-1;
                    for (int j = 0; j < jobs; j++)
                        if (running[j].pid == 0) { slot = (size_t)j; break; }
                    if (slot == (size_t)-1) break;
                    FILE *out = tmpfile();
                    FILE *err = tmpfile();
                    if (!out || !err) {
                        if (out) fclose(out);
                        if (err) fclose(err);
                        parallel_ok = 0;
                        break;
                    }
                    fflush(stdout);
                    fflush(stderr);
                    pid_t pid = fork();
                    if (pid < 0) {
                        fclose(out);
                        fclose(err);
                        parallel_ok = 0;
                        break;
                    }
                    if (pid == 0) {
                        dup2(fileno(out), STDOUT_FILENO);
                        dup2(fileno(err), STDERR_FILENO);
                        fclose(out);
                        fclose(err);
                        char *test_argv[] = {artifact, items[next].name, NULL};
                        execvp(test_argv[0], test_argv);
                        _exit(127);
                    }
                    running[slot].pid = pid;
                    running[slot].item = next;
                    running[slot].out = out;
                    running[slot].err = err;
                    active++;
                    next++;
                }
                if (active == 0) break;
                int wstatus = 0;
                pid_t w = waitpid(-1, &wstatus, 0);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                size_t slot = (size_t)-1;
                for (int j = 0; j < jobs; j++)
                    if (running[j].pid == w) { slot = (size_t)j; break; }
                if (slot == (size_t)-1) continue;
                int rc = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus)
                        : WIFSIGNALED(wstatus) ? 128 + WTERMSIG(wstatus) : 1;
                char *out = read_tmp_stream(running[slot].out);
                char *err = read_tmp_stream(running[slot].err);
                fclose(running[slot].out);
                fclose(running[slot].err);
                running[slot].pid = 0;
                size_t idx = running[slot].item;
                finish_test_result(items[idx].name, items[idx].expect_panic,
                                    rc, out, err, passed_total, failed_total);
                free(out);
                free(err);
                active--;
                finished++;
            }
            for (size_t i = next; i < selected; i++) {
                char *test_argv[] = {artifact, items[i].name, NULL};
                int rc = cfpkg_run_process(test_argv);
                finish_test_result(items[i].name, items[i].expect_panic, rc,
                                    NULL, NULL, passed_total, failed_total);
            }
            free(running);
            free(items);
            dirlist_free(&names);
            free(artifact);
            return 0;
        }
    }
#endif
    for (size_t i = 0; i < selected; i++) {
        char *test_argv[] = {artifact, items[i].name, NULL};
        int rc = cfpkg_run_process(test_argv);
        finish_test_result(items[i].name, items[i].expect_panic, rc, NULL, NULL,
                            passed_total, failed_total);
    }
    free(items);
    dirlist_free(&names);
    free(artifact);
    return 0;
}

static int collect_integration_test_paths(const char *root, DirList *paths) {
    char *tests_dir = join_path(root, "tests");
    if (!tests_dir) return -1;
    DIR *dir = opendir(tests_dir);
    if (!dir) {
        free(tests_dir);
        return 0;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        const char *fn = entry->d_name;
        if (!fn[0] || fn[0] == '.') continue;
        size_t flen = strlen(fn);
        char *full = join_path(tests_dir, fn);
        if (!full) {
            closedir(dir);
            free(tests_dir);
            return -1;
        }
        char rel[CFPKG_PATH_MAX];
        if (cfpkg_is_regular_file(full) && flen > 3 &&
            !strcmp(fn + flen - 3, ".rs")) {
            if (snprintf(rel, sizeof(rel), "tests/%s", fn) < (int)sizeof(rel) &&
                dirlist_append(paths, rel) != 0) {
                free(full);
                closedir(dir);
                free(tests_dir);
                return -1;
            }
        } else if (cfpkg_is_directory(full)) {
            char *main_rs = join_path(full, "main.rs");
            if (main_rs && cfpkg_is_regular_file(main_rs)) {
                if (snprintf(rel, sizeof(rel), "tests/%s/main.rs", fn) <
                        (int)sizeof(rel) &&
                    dirlist_append(paths, rel) != 0) {
                    free(main_rs);
                    free(full);
                    closedir(dir);
                    free(tests_dir);
                    return -1;
                }
            }
            free(main_rs);
        }
        free(full);
    }
    closedir(dir);
    free(tests_dir);
    dirlist_sort(paths);
    return 0;
}

static char *integration_test_name(const char *rel) {
    const char *p = rel;
    if (!strncmp(p, "tests/", 6)) p += 6;
    const char *slash = strchr(p, '/');
    size_t len = slash ? (size_t)(slash - p) : strlen(p);
    if (!slash && len > 3 && !strcmp(p + len - 3, ".rs")) len -= 3;
    if (!len) len = strlen(p);
    return dup_text(p, len);
}

static int single_test(const BuildOptions *opts, const char *argv0,
                        LoadedPackage pkg) {
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) return status;
    const char *backend = target->backend ? target->backend : "native";
    if (strcmp(backend, "native") != 0) {
        errorf("cfpkg test only supports native targets (target '%s' uses %s)",
               target->name, backend);
        free(cfabric_path);
        free_loaded(&pkg);
        return 2;
    }
    const CfPkgBinary *selected_bin = NULL;
    int selected_lib = 0;
    char selection_error[256];
    if (resolve_target_selection(pkg.manifest, opts, &selected_bin,
                                 &selected_lib, selection_error,
                                 sizeof(selection_error)) != 0) {
        errorf("%s", selection_error);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    DirList itest_paths = {0};
    DirList itest_names = {0};
    if (!selected_bin && !selected_lib &&
        collect_integration_test_paths(pkg.root, &itest_paths) != 0) {
        errorf("out of memory");
        dirlist_free(&itest_paths);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    BuildSpec *specs = (BuildSpec *)calloc(
        pkg.manifest->bin_count + 1 + itest_paths.count, sizeof(*specs));
    if (!specs) {
        errorf("out of memory");
        dirlist_free(&itest_paths);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    size_t spec_count = 0;
    if (selected_bin) {
        specs[spec_count].is_lib = 0;
        specs[spec_count].name = selected_bin->name;
        specs[spec_count].path = selected_bin->path;
        spec_count++;
    } else if (selected_lib) {
        specs[spec_count].is_lib = 1;
        specs[spec_count].name = pkg.manifest->lib_name;
        specs[spec_count].path = pkg.manifest->lib_path;
        spec_count++;
    } else {
        if (pkg.manifest->has_lib) {
            specs[spec_count].is_lib = 1;
            specs[spec_count].name = pkg.manifest->lib_name;
            specs[spec_count].path = pkg.manifest->lib_path;
            spec_count++;
        }
        for (size_t i = 0; i < pkg.manifest->bin_count; i++) {
            specs[spec_count].is_lib = 0;
            specs[spec_count].name = pkg.manifest->bins[i].name;
            specs[spec_count].path = pkg.manifest->bins[i].path;
            spec_count++;
        }
        /* Cargo-style integration tests: tests/<name>.rs and tests/<name>/main.rs. */
        for (size_t i = 0; i < itest_paths.count; i++) {
            char *tname = integration_test_name(itest_paths.items[i]);
            if (!tname || dirlist_append(&itest_names, tname) != 0) {
                free(tname);
                errorf("out of memory");
                dirlist_free(&itest_paths);
                dirlist_free(&itest_names);
                free(specs);
                free(cfabric_path);
                free_loaded(&pkg);
                return 1;
            }
            free(tname);
            specs[spec_count].is_lib = 0;
            specs[spec_count].name = itest_names.items[i];
            specs[spec_count].path = itest_paths.items[i];
            spec_count++;
        }
    }
    if (spec_count == 0) {
        errorf("package '%s' has no testable targets", pkg.manifest->name);
        free(specs);
        free(cfabric_path);
        free_loaded(&pkg);
        return 1;
    }
    size_t passed = 0, failed = 0;
    status = 0;
    for (size_t i = 0; i < spec_count; i++) {
        if (ensure_target_graph(&pkg, &specs[i], 1, &features) != 0) {
            status = 1;
            break;
        }
        char *artifact = NULL;
        status = do_build(&pkg, &profile, &pkg.graph, pkg.target_base,
                          target, &features, &specs[i], cfabric_path, 0, 1, opts->assume_deps_checked, opts,
                          &artifact);
        if (status != 0) break;
        if (run_test_artifact(artifact, opts, pkg.manifest->name,
                              &passed, &failed) != 0) {
            status = 1;
            break;
        }
    }
    free(specs);
    dirlist_free(&itest_paths);
    dirlist_free(&itest_names);
    free(cfabric_path);
    free_loaded(&pkg);
    if (status != 0) return status;
    if (opts->test_list || opts->test_no_run) return 0;
    if (failed) {
        printf("test result: FAILED. %zu passed; %zu failed\n", passed, failed);
        return 1;
    }
    printf("test result: ok. %zu passed; 0 failed\n", passed);
    return 0;
}

typedef enum {
    CMD_BUILD,
    CMD_RUN,
    CMD_CHECK,
    CMD_TEST,
    CMD_INSTALL
} CmdKind;

/* Cargo owns target discovery, dependency resolution and caching for
 * opted-in packages. Never retry a failed CFabric compilation with Cargo. */
static int cargo_command(const LoadedPackage *pkg, CmdKind kind,
                         const BuildOptions *opts, int argc, char **argv) {
    if (!cfpkg_is_regular_file("Cargo.toml")) {
        errorf("package.toolchain = 'cargo' requires a local Cargo.toml");
        return 1;
    }
    int cross = strcmp(opts->target, "host") != 0;
    if (cross && (kind == CMD_RUN || (kind == CMD_TEST && !opts->test_no_run))) {
        errorf("the Cargo toolchain requires --target host to run programs or tests");
        return 2;
    }
    if (kind == CMD_RUN && (opts->lib_requested || !pkg->manifest->bin_count)) {
        errorf("cannot run a library target");
        return 1;
    }
    char *dir = join_path(pkg->target_base, "target");
    size_t capacity = 20 + 2 * opts->feature_arg_count +
                      (size_t)(argc - opts->arg_start);
    char **args = calloc(capacity, sizeof(*args));
    if (!dir || !args) {
        free(dir);
        free(args);
        errorf("out of memory");
        return 1;
    }
    size_t n = 0;
    args[n++] = "cargo";
    args[n++] = kind == CMD_BUILD ? "build" : kind == CMD_CHECK ? "check" :
                kind == CMD_RUN ? "run" : "test";
    args[n++] = "--manifest-path";
    args[n++] = "Cargo.toml";
    args[n++] = "--package";
    args[n++] = pkg->manifest->name;
    args[n++] = "--target-dir";
    args[n++] = dir;
    if (cross) {
        args[n++] = "--target";
        args[n++] = (char *)opts->target;
    }
    if (opts->release) args[n++] = "--release";
    if (opts->profile) {
        args[n++] = "--profile";
        args[n++] = (char *)opts->profile;
    }
    if (opts->lib_requested) args[n++] = "--lib";
    if (opts->bin) {
        args[n++] = "--bin";
        args[n++] = (char *)opts->bin;
    }
    if (opts->all_features) args[n++] = "--all-features";
    if (opts->no_default_features) args[n++] = "--no-default-features";
    for (size_t i = 0; i < opts->feature_arg_count; i++) {
        args[n++] = "--features";
        args[n++] = (char *)opts->feature_args[i];
    }
    if (kind == CMD_TEST) {
        if (opts->test_no_run) args[n++] = "--no-run";
    }
    int have_passthrough = opts->arg_start < argc;
    int need_test_sep = kind == CMD_TEST &&
        (opts->test_list || opts->test_pattern);
    if (have_passthrough || need_test_sep) {
        args[n++] = "--";
        if (need_test_sep && opts->test_list) args[n++] = "--list";
        else if (need_test_sep && opts->test_pattern)
            args[n++] = (char *)opts->test_pattern;
        for (int i = opts->arg_start; i < argc; i++) args[n++] = argv[i];
    }
    fprintf(stderr, "   Using Cargo for %s\n", pkg->manifest->name);
    int status = cfpkg_run_process(args);
    free(args);
    free(dir);
    return status < 0 ? 1 : status;
}

static int external_toolchain(const CfPkgManifest *manifest) {
    return manifest->use_make || manifest->use_configure ||
           manifest->use_meson || manifest->use_cmake;
}

static const char *external_toolchain_name(const CfPkgManifest *manifest) {
    if (manifest->use_configure) return "configure";
    if (manifest->use_meson) return "meson";
    if (manifest->use_cmake) return "cmake";
    return "make";
}

static char *external_artifact(const LoadedPackage *pkg, const char *name) {
    const CfPkgManifest *manifest = pkg->manifest;
    if (manifest->use_meson) {
        char *dir = join_path(pkg->root, "build/cfabric");
        char *path = dir ? join_path(dir, name) : NULL;
        free(dir);
        return path;
    }
    if (manifest->use_cmake) {
        char *dir = join_path(pkg->root, "build/cfabric");
        char *path = dir ? join_path(dir, name) : NULL;
        free(dir);
        return path;
    }
    return join_path(pkg->root, name);
}

/* C projects whose build system owns the source list, flags and platform
 * definitions. configure runs in-tree or in build/ depending on the toolchain;
 * Meson and CMake always use build/cfabric so cfpkg clean can remove it. */
static int external_command(const LoadedPackage *pkg, CmdKind kind,
                            const BuildOptions *opts, int argc, char **argv) {
    const CfPkgManifest *manifest = pkg->manifest;
    if (strcmp(opts->target, "host")) {
        errorf("the %s toolchain only supports --target host",
               external_toolchain_name(manifest));
        return 2;
    }
    if (opts->lib_requested || (opts->bin && !manifest->use_make) || opts->all_features ||
        opts->no_default_features || opts->feature_arg_count || opts->profile ||
        opts->release || kind == CMD_CHECK || kind == CMD_TEST) {
        errorf("the %s toolchain only supports build and run on the host target",
               external_toolchain_name(manifest));
        return 2;
    }
    if (manifest->use_make && !cfpkg_is_regular_file("Makefile")) {
        errorf("package.toolchain = 'make' requires a local Makefile");
        return 1;
    }
    if (manifest->use_configure && !cfpkg_is_regular_file("configure")) {
        errorf("package.toolchain = 'configure' requires a local configure script");
        return 1;
    }
    if (manifest->use_meson && !cfpkg_is_regular_file("meson.build")) {
        errorf("package.toolchain = 'meson' requires a local meson.build");
        return 1;
    }
    if (manifest->use_cmake && !cfpkg_is_regular_file("CMakeLists.txt")) {
        errorf("package.toolchain = 'cmake' requires a local CMakeLists.txt");
        return 1;
    }
    const char *tool = external_toolchain_name(manifest);
    const CfPkgBinary *binary = NULL;
    int library = 0;
    char error[256];
    if (resolve_target_selection(manifest, opts, &binary, &library, error, sizeof(error))) {
        errorf("%s", error);
        return 2;
    }
    if (kind == CMD_RUN) {
        if (!binary && manifest->bin_count == 1) binary = &manifest->bins[0];
        if (!binary && manifest->use_make) {
            for (size_t i = 0; i < manifest->bin_count; i++)
                if (!strcmp(manifest->bins[i].name, manifest->name)) binary = &manifest->bins[i];
        }
        if (!binary) {
            errorf("the %s toolchain requires a single binary target%s", tool,
                   manifest->use_make ? " or --bin NAME" : " to run");
            return 1;
        }
        int status = external_command(pkg, CMD_BUILD, opts, argc, argv);
        if (status != 0) return status;
        char *artifact = external_artifact(pkg, binary->name);
        if (!artifact || access(artifact, X_OK) != 0) {
            errorf("the %s toolchain did not produce an executable '%s'",
                   tool, artifact ? artifact : binary->name);
            free(artifact);
            return 1;
        }
        char **run_args = calloc((size_t)(argc - opts->arg_start) + 2,
                                 sizeof(*run_args));
        if (!run_args) {
            free(artifact);
            errorf("out of memory");
            return 1;
        }
        run_args[0] = artifact;
        for (int i = opts->arg_start; i < argc; i++)
            run_args[i - opts->arg_start + 1] = argv[i];
        status = cfpkg_run_process(run_args);
        free(artifact);
        free(run_args);
        return status < 0 ? 1 : status;
    }
    fprintf(stderr, "   Using %s for %s\n",
            manifest->use_configure ? "configure" :
            manifest->use_meson ? "Meson" :
            manifest->use_cmake ? "CMake" : "Make",
            manifest->name);
    int status = 0;
    if (manifest->use_meson) {
        if (!cfpkg_is_regular_file("build/cfabric/build.ninja")) {
            char *setup[] = {(char *)"meson", (char *)"setup", (char *)"build/cfabric",
                             (char *)"--backend=ninja", NULL};
            status = cfpkg_run_process(setup);
        }
        if (status == 0) {
            char *compile[] = {(char *)"meson", (char *)"compile",
                               (char *)"-C", (char *)"build/cfabric", NULL};
            status = cfpkg_run_process(compile);
        }
    } else if (manifest->use_cmake) {
        char *configure[] = {(char *)"cmake", (char *)"-S", (char *)".",
                             (char *)"-B", (char *)"build/cfabric", NULL};
        status = cfpkg_run_process(configure);
        if (status == 0) {
            char *compile[] = {(char *)"cmake", (char *)"--build",
                               (char *)"build/cfabric", NULL};
            status = cfpkg_run_process(compile);
        }
    } else {
        if (manifest->use_configure) {
            char *configure[] = {(char *)"sh", (char *)"./configure", NULL};
            status = cfpkg_run_process(configure);
        }
        if (status == 0) {
            char *compile[] = {(char *)"make",
                               binary ? binary->name : manifest->use_make ? (char *)"all" : NULL, NULL};
            status = cfpkg_run_process(compile);
        }
    }
    return status < 0 ? 1 : status;
}

static int install_package(const BuildOptions *opts, const char *argv0,
                           LoadedPackage pkg);

static int dispatch_single(CmdKind kind, int argc, char **argv,
                           const BuildOptions *opts, const char *argv0) {
    LoadedPackage pkg;
    if (load_build_package(&pkg, !opts->cfabric) != 0) return 1;
    if (kind == CMD_INSTALL) return install_package(opts, argv0, pkg);
    if (external_toolchain(pkg.manifest)) {
        if (opts->cfabric) {
            errorf("the %s toolchain does not support --cfabric",
                   external_toolchain_name(pkg.manifest));
            free_loaded(&pkg);
            return 2;
        }
        if (opts->package || opts->workspace) {
            errorf("the %s toolchain does not support --package or --workspace",
                   external_toolchain_name(pkg.manifest));
            free_loaded(&pkg);
            return 2;
        }
        int status = external_command(&pkg, kind, opts, argc, argv);
        free_loaded(&pkg);
        return status;
    }
    if (pkg.manifest->use_cargo && !opts->cfabric) {
        int status = cargo_command(&pkg, kind, opts, argc, argv);
        free_loaded(&pkg);
        return status;
    }
    if (kind == CMD_BUILD) return single_build(opts, argv0, pkg);
    if (kind == CMD_RUN) return single_run(argc, argv, opts, argv0, pkg);
    if (kind == CMD_CHECK) return single_check(opts, argv0, pkg);
    return single_test(opts, argv0, pkg);
}

static int run_single_at(const char *dir, CmdKind kind, int argc, char **argv,
                         const BuildOptions *opts, const char *argv0) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) {
        errorf("cannot determine current directory: %s", strerror(errno));
        return 1;
    }
    if (chdir(dir) != 0) {
        errorf("cannot enter package directory '%s': %s", dir, strerror(errno));
        return 1;
    }
    int status = dispatch_single(kind, argc, argv, opts, argv0);
    if (restore_cwd(cwd, NULL, 0) != 0) {
        errorf("cannot restore working directory '%s': %s", cwd, strerror(errno));
        if (status == 0) status = 1;
    }
    return status;
}

static int workspace_find_member(const char *ws_root_abs,
                                 const CfPkgManifest *ws_manifest,
                                 const char *package_name,
                                 const char *ws_root_display,
                                 char **dir_out, char *error,
                                 size_t error_size) {
    *dir_out = NULL;
    if (ws_manifest->has_package && ws_manifest->name &&
        !strcmp(ws_manifest->name, package_name)) {
        *dir_out = dup_text(ws_root_abs, strlen(ws_root_abs));
        return *dir_out ? 0 : -1;
    }
    char **dirs = NULL;
    size_t count = 0;
    if (expand_workspace_members(ws_root_abs, ws_manifest, &dirs, &count, error,
                                 error_size) != 0)
        return -1;
    int found = 0;
    for (size_t i = 0; i < count; i++) {
        CfPkgManifest *member = NULL;
        char local_error[256];
        if (load_manifest_at(dirs[i], &member, local_error,
                             sizeof(local_error)) != 0)
            continue;
        if (member->has_package && member->name &&
            !strcmp(member->name, package_name)) {
            *dir_out = dup_text(dirs[i], strlen(dirs[i]));
            cfpkg_manifest_free(member);
            found = 1;
            break;
        }
        cfpkg_manifest_free(member);
    }
    for (size_t i = 0; i < count; i++) free(dirs[i]);
    free(dirs);
    if (!found) {
        snprintf(error, error_size,
                 "package '%s' is not a member of workspace '%s'",
                 package_name, ws_root_display);
        return -1;
    }
    return 0;
}

static int dispatch_workspace_command(CmdKind kind, int argc, char **argv,
                                      const BuildOptions *opts,
                                      const char *argv0, int *handled) {
    *handled = 0;
    char error[512];
    char *local_root = cfpkg_find_package_root(error, sizeof(error));
    if (!local_root) {
        errorf("%s", error);
        *handled = 1;
        return 1;
    }
    CfPkgManifest *local = NULL;
    if (load_manifest_at(local_root, &local, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(local_root);
        *handled = 1;
        return 1;
    }
    char *local_abs = normalize_abs_path(local_root);
    char *ws_root = NULL;
    char *ws_display = NULL;
    CfPkgManifest *ws = NULL;
    int status = 0;
    if (!local_abs) {
        errorf("out of memory");
        cfpkg_manifest_free(local);
        free(local_root);
        *handled = 1;
        return 1;
    }
    int virtual_root = local->has_workspace && !local->has_package;
    if (virtual_root) {
        ws_root = dup_text(local_abs, strlen(local_abs));
        ws_display = dup_text(local_root, strlen(local_root));
        ws = local;
        local = NULL;
    } else if (opts->package) {
        char *discovered = discover_workspace_root(local_abs, local);
        if (discovered) {
            ws_root = discovered;
            ws_display = dup_text(local_root, strlen(local_root));
            /* Find the workspace root's user-visible path from cwd traversal. */
            free(ws_display);
            ws_display = dup_text(ws_root, strlen(ws_root));
            if (load_manifest_at(ws_root, &ws, error, sizeof(error)) != 0) {
                errorf("%s", error);
                free(ws_root);
                free(ws_display);
                free(local_abs);
                free(local_root);
                cfpkg_manifest_free(local);
                *handled = 1;
                return 1;
            }
        } else if (local->has_package && local->name &&
                   !strcmp(local->name, opts->package)) {
            free(local_abs);
            free(local_root);
            cfpkg_manifest_free(local);
            *handled = 0;
            return 0;
        } else {
            errorf("package '%s' was not found in a workspace", opts->package);
            free(local_abs);
            free(local_root);
            cfpkg_manifest_free(local);
            *handled = 1;
            return 1;
        }
    } else if (opts->workspace) {
        char *discovered = discover_workspace_root(local_abs, local);
        if (discovered) {
            ws_root = discovered;
            ws_display = dup_text(ws_root, strlen(ws_root));
            if (!ws_display ||
                load_manifest_at(ws_root, &ws, error, sizeof(error)) != 0) {
                errorf("%s", ws_display ? error : "out of memory");
                free(ws_display);
                free(ws_root);
                free(local_abs);
                free(local_root);
                cfpkg_manifest_free(local);
                *handled = 1;
                return 1;
            }
        }
    }
    if (!ws) {
        free(local_abs);
        free(local_root);
        cfpkg_manifest_free(local);
        *handled = 0;
        return 0;
    }
    *handled = 1;
    if (opts->package) {
        char *member_dir = NULL;
        if (workspace_find_member(ws_root, ws, opts->package, ws_display,
                                  &member_dir, error, sizeof(error)) != 0) {
            errorf("%s", error);
            status = 1;
        } else {
            status = run_single_at(member_dir, kind, argc, argv, opts, argv0);
            free(member_dir);
        }
    } else if (opts->bin || opts->lib_requested) {
        char **dirs = NULL;
        size_t count = 0;
        if (workspace_select_dirs(ws_root, ws, 0, &dirs, &count, error,
                                  sizeof(error)) != 0) {
            errorf("%s", error);
            status = 1;
        } else {
            char *matched_dir = NULL;
            size_t matched_count = 0;
            for (size_t i = 0; i < count; i++) {
                CfPkgManifest *member = NULL;
                char local_error[256];
                if (load_manifest_at(dirs[i], &member, local_error,
                                     sizeof(local_error)) != 0)
                    continue;
                int matches = 0;
                if (member->has_package) {
                    if (opts->bin) {
                        for (size_t b = 0; b < member->bin_count; b++) {
                            if (!strcmp(member->bins[b].name, opts->bin)) {
                                matches = 1;
                                break;
                            }
                        }
                    } else if (opts->lib_requested && member->has_lib) {
                        matches = 1;
                    }
                }
                if (matches) {
                    free(matched_dir);
                    matched_dir = dup_text(dirs[i], strlen(dirs[i]));
                    matched_count++;
                }
                cfpkg_manifest_free(member);
            }
            if (matched_count == 1) {
                status = run_single_at(matched_dir, kind, argc, argv, opts,
                                       argv0);
            } else if (matched_count == 0) {
                if (opts->bin)
                    errorf("no package member in workspace '%s' defines binary target '%s'",
                           ws_display, opts->bin);
                else
                    errorf("no package member in workspace '%s' has a library target",
                           ws_display);
                status = 1;
            } else {
                errorf("multiple package members in workspace '%s' match the target; use -p <package>",
                       ws_display);
                status = 1;
            }
            free(matched_dir);
            for (size_t i = 0; i < count; i++) free(dirs[i]);
            free(dirs);
        }
    } else if (kind == CMD_RUN) {
        char **dirs = NULL;
        size_t count = 0;
        if (workspace_select_dirs(ws_root, ws, opts->workspace ? 0 : 1,
                                  &dirs, &count, error,
                                  sizeof(error)) != 0) {
            errorf("%s", error);
            status = 1;
        } else {
            char *bin_dir = NULL;
            size_t bin_count = 0;
            for (size_t i = 0; i < count; i++) {
                CfPkgManifest *member = NULL;
                char local_error[256];
                if (load_manifest_at(dirs[i], &member, local_error,
                                     sizeof(local_error)) != 0)
                    continue;
                if (member->has_package && member->bin_count > 0) {
                    free(bin_dir);
                    bin_dir = dup_text(dirs[i], strlen(dirs[i]));
                    bin_count++;
                }
                cfpkg_manifest_free(member);
            }
            if (bin_count == 1) {
                status = run_single_at(bin_dir, CMD_RUN, argc, argv, opts,
                                       argv0);
            } else if (bin_count == 0) {
                errorf("workspace '%s' has no binary packages", ws_display);
                status = 1;
            } else {
                errorf("workspace '%s' has multiple binaries; use -p <package>",
                       ws_display);
                status = 1;
            }
            free(bin_dir);
            for (size_t i = 0; i < count; i++) free(dirs[i]);
            free(dirs);
        }
    } else {
        char **dirs = NULL;
        size_t count = 0;
        if (workspace_select_dirs(ws_root, ws, opts->workspace ? 0 : 1,
                                  &dirs, &count, error,
                                  sizeof(error)) != 0) {
            errorf("%s", error);
            status = 1;
        } else {
            int any_failed = 0;
            g_suppress_lockfile = 1;
            for (size_t i = 0; i < count; i++) {
                CfPkgManifest *member = NULL;
                char local_error[512];
                if (load_manifest_at(dirs[i], &member, local_error,
                                     sizeof(local_error)) != 0) {
                    errorf("%s", local_error);
                    any_failed = 1;
                    continue;
                }
                if (member->has_workspace && !member->has_package) {
                    errorf("workspace member '%s' is a virtual workspace",
                           dirs[i]);
                    any_failed = 1;
                    cfpkg_manifest_free(member);
                    continue;
                }
                int rc = run_single_at(dirs[i], kind, argc, argv, opts,
                                       argv0);
                if (rc != 0) any_failed = 1;
                cfpkg_manifest_free(member);
            }
            g_suppress_lockfile = 0;
            if (write_workspace_lockfile(ws_root, error, sizeof(error)) != 0) {
                errorf("cannot write cfpkg.lock: %s", error);
                any_failed = 1;
            }
            for (size_t i = 0; i < count; i++) free(dirs[i]);
            free(dirs);
            status = any_failed ? 1 : 0;
        }
    }
    cfpkg_manifest_free(ws);
    cfpkg_manifest_free(local);
    free(local_abs);
    free(local_root);
    free(ws_root);
    free(ws_display);
    return status;
}

static int dispatch_command(CmdKind kind, int argc, char **argv,
                            const BuildOptions *opts, const char *argv0) {
    int handled = 0;
    int status = dispatch_workspace_command(kind, argc, argv, opts, argv0,
                                            &handled);
    if (handled) return status;
    return dispatch_single(kind, argc, argv, opts, argv0);
}

/* Keep discovery and hashing out of the build path itself. The lockfile
 * resolves all path dependencies (including optional/dev dependencies), so
 * those manifests and trees are also inputs to a build command. */
static int watch_add_path(DirList *paths, const char *dir, const char *rel) {
    if (!rel) return 0;
    char *path = resolve_relative_path(dir, rel);
    int status = path ? dirlist_add(paths, path) : -1;
    free(path);
    return status;
}

static int watch_collect_packages(const char *base, const char *root,
                                  DirList *packages, DirList *inputs) {
    if (dirlist_add(packages, base) != 0 || dirlist_add(packages, root) != 0)
        return -1;
    for (size_t i = 0; i < packages->count; i++) {
        const char *dir = packages->items[i];
        struct stat st;
        if (stat(dir, &st) == 0) {
            int seen = 0;
            for (size_t j = 0; j < i; j++) {
                struct stat prior;
                if (stat(packages->items[j], &prior) == 0 &&
                    st.st_dev == prior.st_dev && st.st_ino == prior.st_ino) {
                    seen = 1;
                    break;
                }
            }
            if (seen) continue;
        }
        CfPkgManifest *m = NULL;
        char error[512];
        /* A missing or malformed manifest is still watched and may be fixed. */
        if (load_manifest_at(dir, &m, error, sizeof(error)) != 0) continue;
        int status = 0;
        if (inputs) {
            for (size_t j = 0; !status && j < m->bin_count; j++)
                status = watch_add_path(inputs, dir, m->bins[j].path);
            if (!status) status = watch_add_path(inputs, dir, m->lib_path);
            if (!status) status = watch_add_path(inputs, dir, m->build_script_path);
        }
        if (m->has_workspace && (!strcmp(dir, base) || !strcmp(dir, root))) {
            char **members = NULL;
            size_t count = 0;
            if (expand_workspace_members(dir, m, &members, &count,
                                         error, sizeof(error)) == 0) {
                for (size_t j = 0; j < count; j++) {
                    if (dirlist_add(packages, members[j]) != 0) status = -1;
                    free(members[j]);
                }
                free(members);
            }
        }
        for (size_t j = 0; !status && j < m->dependency_count + m->dev_dependency_count; j++) {
            const CfPkgDependency *dep = j < m->dependency_count
                ? &m->dependencies[j] : &m->dev_dependencies[j - m->dependency_count];
            status = watch_add_path(packages, dir, dep->path);
        }
        cfpkg_manifest_free(m);
        if (status != 0) return status;
    }
    return 0;
}

static int watch_hash_path(CfPkgSha256 *ctx, const char *path,
                           char *error, size_t error_size) {
    struct stat st;
    sha_update_text(ctx, path);
    if (stat(path, &st) != 0) {
        sha_update_text(ctx, "missing");
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        sha_update_text(ctx, "directory");
        return sha_hash_tree(ctx, path, 1, error, error_size);
    }
    if (S_ISREG(st.st_mode)) sha_hash_stat(ctx, &st);
    return 0;
}

static int watch_snapshot(const DirList *paths, unsigned char digest[32],
                          char *error, size_t error_size) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    for (size_t i = 0; i < paths->count; i++) {
        if (watch_hash_path(&ctx, paths->items[i], error, error_size) != 0)
            return -1;
    }
    cfpkg_sha256_final(&ctx, digest);
    return 0;
}

static int watch_script_inputs(const char *target_base, const DirList *packages,
                               DirList *paths, int *changed) {
    char target_dir[CFPKG_PATH_MAX];
    int n = snprintf(target_dir, sizeof(target_dir), "%s/target", target_base);
    if (n < 0 || (size_t)n >= sizeof(target_dir)) return -1;
    for (size_t i = 0; i < packages->count; i++) {
        char state_path[CFPKG_PATH_MAX];
        if (build_script_cache_path(state_path, sizeof(state_path), target_dir,
                                    packages->items[i], "state") != 0) continue;
        BuildScriptState state;
        if (build_state_load(state_path, &state) != 0) continue;
        int status = 0;
        for (size_t j = 0; j < state.watch_count; j++) {
            const char *path = state.watches[j].path;
            /* OUT_DIR and other generated files must not retrigger builds. */
            if (path_in_dir(path, target_dir))
                continue;
            size_t count = paths->count;
            if (dirlist_add(paths, path) != 0) status = -1;
            else if (changed && paths->count != count) {
                /* The first script run may have discovered this input before
                 * a long compilation. Check its recorded build-time hash. */
                char hash[65], error[256];
                if (hash_path_value(path, hash, error, sizeof(error)) != 0 ||
                    strcmp(hash, state.watches[j].hash))
                    *changed = 1;
            }
        }
        build_state_free(&state);
        if (status != 0) return status;
    }
    return 0;
}

/* Start each build with fresh provider state. In particular, native graph
 * construction can exit on invalid input, and the next edit must recover. */
static int watch_once(int argc, char **argv) {
    fflush(NULL);
#ifdef _WIN32
    /* No fork isolation on Windows: run the build in-process (watch
     * rebuilds may accumulate provider state, unlike the forked model). */
    {
        int status = cfpkg_native(argc, argv, "build");
        if (status < 0) status = cfpkg_cmd_build(argc, argv, argv[0]);
        return status < 0 ? 1 : status;
    }
#else
    pid_t pid = fork();
    if (pid < 0) {
        errorf("cannot start build: %s", strerror(errno));
        return 1;
    }
    if (!pid) {
        int status = cfpkg_native(argc, argv, "build");
        if (status < 0) status = cfpkg_cmd_build(argc, argv, argv[0]);
        exit(status);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif /* !_WIN32 */
}

int cfpkg_watch_build(int argc, char **argv) {
    int count = 2;
    for (int i = 2; i < argc; i++)
        if (strcmp(argv[i], "--watch")) argv[count++] = argv[i];
    argv[count] = NULL;
    argc = count;
    /* The flag is stripped so the build does not recurse into watch mode;
     * tell the forked build it is a watch build via the environment. */
    setenv("CFPKG_WATCH", "1", 1);
    char error[512];
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    fprintf(stderr, "    Watching %s (Ctrl-C to stop)\n", root);
    for (;;) {
        DirList packages = {0}, scripts = {0};
        CfPkgManifest *m = NULL;
        char *ws = NULL;
        int external = 0;
        if (load_manifest_at(root, &m, error, sizeof(error)) == 0) {
            external = external_toolchain(m);
            ws = discover_workspace_root(root, m);
            cfpkg_manifest_free(m);
        }
        const char *base = ws ? ws : root;
        unsigned char before[32], script_before[32], now[32];
        error[0] = '\0';
        int rc = watch_collect_packages(base, root, &packages, &scripts);
        if (!rc) rc = watch_script_inputs(base, &packages, &scripts, NULL);
        if (!rc) rc = watch_snapshot(&packages, before, error, sizeof(error));
        if (!rc) rc = watch_snapshot(&scripts, script_before, error, sizeof(error));
        if (rc != 0) {
            errorf("cannot scan package inputs: %s", error[0] ? error : "out of memory");
        } else {
            /* Snapshot *before* dispatch, so edits made while compiling are
             * still visible on the next poll. The build remains synchronous. */
            char *manifest_path = package_manifest_path(root);
            int status = 1;
            if (manifest_path && cfpkg_is_regular_file(manifest_path) &&
                chdir(root) == 0)
                status = watch_once(argc, argv);
            else
                errorf("package manifest not found");
            free(manifest_path);
            if (status) fprintf(stderr, "cfpkg: build failed; waiting for changes\n");
            /* Make and configure-style tools can rewrite arbitrary files
             * in the source tree. Baseline those outputs after the build,
             * retaining the pre-build snapshot of declared source paths. */
            if (external && watch_snapshot(&packages, before, error, sizeof(error)) != 0)
                rc = -1;
            /* Newly discovered rerun-if-changed inputs are not themselves
             * a change. Check the original snapshots before adding them. */
            DirList discovered = {0};
            int changed = 0;
            if (watch_collect_packages(base, root, &discovered, NULL) != 0)
                rc = -1;
            else if (discovered.count != packages.count)
                changed = 1;
            else for (size_t i = 0; i < packages.count && !changed; i++)
                changed = strcmp(packages.items[i], discovered.items[i]) != 0;
            dirlist_free(&discovered);
            size_t old_count = scripts.count;
            if (watch_script_inputs(base, &packages, &scripts, &changed) != 0)
                rc = -1;
            if (!rc && scripts.count != old_count) {
                DirList prefix = scripts;
                prefix.count = old_count;
                if (watch_snapshot(&scripts, now, error, sizeof(error)) != 0)
                    rc = -1;
                else {
                    unsigned char old_script[32];
                    changed = changed ||
                              watch_snapshot(&prefix, old_script, error, sizeof(error)) != 0 ||
                              memcmp(script_before, old_script, sizeof(old_script));
                    if (!changed) memcpy(script_before, now, sizeof(now));
                }
            }
            while (!changed && !rc) {
                if (watch_snapshot(&packages, now, error, sizeof(error)) != 0 ||
                    memcmp(before, now, sizeof(now))) break;
                if (watch_snapshot(&scripts, now, error, sizeof(error)) != 0 ||
                    memcmp(script_before, now, sizeof(now))) break;
                const struct timespec delay = {0, 500000000};
                nanosleep(&delay, NULL);
            }
        }
        dirlist_free(&scripts);
        dirlist_free(&packages);
        free(ws);
        if (rc != 0) {
            free(root);
            return 1;
        }
    }
}

int cfpkg_cmd_build(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 0, 0, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(build_help, stdout);
        return 0;
    }
    if (opts.watch) return cfpkg_watch_build(argc, argv);
    return dispatch_command(CMD_BUILD, argc, argv, &opts, argv0);
}

int cfpkg_cmd_run(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 1, 0, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(run_help, stdout);
        return 0;
    }
    return dispatch_command(CMD_RUN, argc, argv, &opts, argv0);
}

int cfpkg_cmd_check(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 0, 0, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(check_help, stdout);
        return 0;
    }
    return dispatch_command(CMD_CHECK, argc, argv, &opts, argv0);
}

int cfpkg_cmd_test(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 0, 0, &opts, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        fputs(test_help, stdout);
        return 0;
    }
    return dispatch_command(CMD_TEST, argc, argv, &opts, argv0);
}

int cfpkg_cmd_clean(int argc, char **argv) {
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fputs(clean_help, stdout);
            return 0;
        }
        errorf("unexpected argument '%s'", arg);
        return 2;
    }
    char error[512];
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    char *abs = normalize_abs_path(root);
    char *ws_root = NULL;
    if (abs) {
        CfPkgManifest *manifest = NULL;
        if (load_manifest_at(abs, &manifest, error, sizeof(error)) == 0) {
            if (manifest->has_workspace && !manifest->has_package)
                ws_root = dup_text(abs, strlen(abs));
            else if (!external_toolchain(manifest))
                ws_root = discover_workspace_root(abs, manifest);
            if (external_toolchain(manifest)) {
                char cwd[4096];
                if (!getcwd(cwd, sizeof(cwd))) {
                    errorf("cannot determine current directory: %s", strerror(errno));
                    cfpkg_manifest_free(manifest);
                    free(ws_root);
                    free(abs);
                    free(root);
                    return 1;
                }
                if (chdir(abs) != 0) {
                    errorf("cannot enter package directory '%s': %s", abs,
                           strerror(errno));
                    cfpkg_manifest_free(manifest);
                    free(ws_root);
                    free(abs);
                    free(root);
                    return 1;
                }
                int status = 0;
                if (manifest->use_meson) {
                    char *clean_args[] = {(char *)"meson", (char *)"compile",
                                          (char *)"-C", (char *)"build/cfabric",
                                          (char *)"--clean", NULL};
                    status = cfpkg_run_process(clean_args);
                } else if (manifest->use_cmake) {
                    char *clean_args[] = {(char *)"cmake", (char *)"--build",
                                          (char *)"build/cfabric",
                                          (char *)"--target", (char *)"clean", NULL};
                    status = cfpkg_run_process(clean_args);
                } else {
                    char *clean_args[] = {(char *)"make", (char *)"clean", NULL};
                    status = cfpkg_run_process(clean_args);
                }
                if (manifest->use_meson || manifest->use_cmake) {
                    char *build_dir = join_path(abs, "build/cfabric");
                    if (build_dir)
                        (void)cfpkg_remove_tree(build_dir, error, sizeof(error));
                    free(build_dir);
                }
                if (restore_cwd(cwd, error, sizeof(error)) != 0) status = -1;
                cfpkg_manifest_free(manifest);
                free(ws_root);
                free(abs);
                free(root);
                return status < 0 ? 1 : status;
            }
            cfpkg_manifest_free(manifest);
        } else {
            errorf("%s", error);
            free(abs);
            free(root);
            return 1;
        }
    } else {
        errorf("out of memory");
        free(root);
        return 1;
    }
    char *base = ws_root ? ws_root : abs;
    char *target = join_path(base, "target");
    if (!target) {
        errorf("out of memory");
        free(ws_root);
        free(abs);
        free(root);
        return 1;
    }
    int status = cfpkg_remove_tree(target, error, sizeof(error));
    if (status != 0) errorf("%s", error);
    free(target);
    free(ws_root);
    free(abs);
    free(root);
    return status != 0 ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* tree                                                                */
/* ------------------------------------------------------------------ */

static void tree_help(FILE *out) {
    fputs("Usage: cfpkg tree [options]\n"
          "\n"
          "Print the package dependency tree.\n"
          "\n"
          "Options:\n"
          "  -p, --package <name>      Show the named workspace member\n"
          "  --workspace               Show every workspace member\n"
          "  --depth <n>               Limit tree display depth\n"
          "  -f, --features <list>         Enable comma- or space-separated features\n"
          "  -n, --no-default-features     Disable the default feature set\n"
          "  -nf <list>                Combine -n and -f <list>\n"
          "  --all-features            Enable every feature\n"
          "  -h, --help                Show this help\n", out);
}

static void tree_print_children(const CfPkgPackageGraph *graph, size_t index,
                                const char *prefix, int depth, int max_depth,
                                DirList *seen) {
    if (max_depth >= 0 && depth >= max_depth) return;
    const CfPkgPackageNode *node = &graph->nodes[index];
    for (size_t j = 0; j < node->dep_count; j++) {
        const char *dep_name = node->dep_names[j];
        size_t dep_index = graph->node_count;
        for (size_t k = 0; k < graph->node_count; k++) {
            if (!strcmp(graph->nodes[k].crate_name, dep_name)) {
                dep_index = k;
                break;
            }
        }
        if (dep_index >= graph->node_count) continue;
        int last = (j + 1 == node->dep_count);
        const CfPkgPackageNode *child = &graph->nodes[dep_index];
        int already = 0;
        for (size_t k = 0; k < seen->count; k++) {
            if (!strcmp(seen->items[k], child->root)) {
                already = 1;
                break;
            }
        }
        printf("%s%s%s v%s (%s)%s\n", prefix, last ? "└── " : "├── ",
               child->package_name, child->version, child->root,
               already ? " (*)" : "");
        if (already) continue;
        if (dirlist_add(seen, child->root) != 0) continue;
        if (max_depth >= 0 && depth + 1 >= max_depth) continue;
        size_t plen = strlen(prefix);
        const char *branch = last ? "    " : "│   ";
        char *child_prefix = (char *)malloc(plen + strlen(branch) + 1);
        if (!child_prefix) continue;
        memcpy(child_prefix, prefix, plen);
        strcpy(child_prefix + plen, branch);
        tree_print_children(graph, dep_index, child_prefix, depth + 1,
                            max_depth, seen);
        free(child_prefix);
    }
}

static int tree_print_dir(const char *dir, const BuildOptions *opts,
                          int max_depth) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) {
        errorf("cannot determine current directory: %s", strerror(errno));
        return 1;
    }
    if (chdir(dir) != 0) {
        errorf("cannot enter package directory '%s': %s", dir,
               strerror(errno));
        return 1;
    }
    LoadedPackage pkg;
    int status = 1;
    char error[512];
    if (load_package(&pkg) != 0) goto restore;
    FeatureSet features;
    if (build_feature_set(pkg.manifest, opts, &features, error,
                          sizeof(error)) != 0) {
        errorf("%s", error);
        goto cleanup;
    }
    int root_is_lib = pkg.manifest->has_lib;
    const char *root_bin_name = NULL;
    const char *root_bin_path = NULL;
    if (!root_is_lib) {
        if (pkg.manifest->bin_count == 0) {
            errorf("package '%s' has no targets", pkg.manifest->name);
            goto cleanup;
        }
        root_bin_name = pkg.manifest->bins[0].name;
        root_bin_path = pkg.manifest->bins[0].path;
    }
    if (build_package_graph(&pkg, 1, root_is_lib, root_bin_name,
                            root_bin_path, &features.activation, 0) != 0)
        goto cleanup;
    const CfPkgPackageNode *root = &pkg.graph.nodes[pkg.graph.root_index];
    printf("%s v%s (%s)\n", pkg.manifest->name, pkg.manifest->version,
           root->root);
    DirList seen;
    memset(&seen, 0, sizeof(seen));
    if (dirlist_add(&seen, root->root) == 0) {
        tree_print_children(&pkg.graph, pkg.graph.root_index, "", 0, max_depth,
                            &seen);
        status = 0;
    }
    dirlist_free(&seen);
cleanup:
    free_loaded(&pkg);
restore:
    if (restore_cwd(cwd, error, sizeof(error)) != 0) {
        errorf("%s", error);
        return 1;
    }
    return status;
}

int cfpkg_cmd_tree(int argc, char **argv) {
    BuildOptions opts;
    memset(&opts, 0, sizeof(opts));
    opts.target = "host";
    int workspace_flag = 0;
    int max_depth = -1;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            tree_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "-p") || !strcmp(arg, "--package")) {
            if (i + 1 >= argc) {
                errorf("%s requires a package name", arg);
                return 2;
            }
            opts.package = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--package=", 10)) {
            if (!arg[10]) {
                errorf("--package requires a package name");
                return 2;
            }
            opts.package = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--workspace")) {
            workspace_flag = 1;
            continue;
        }
        if (!strcmp(arg, "--depth")) {
            if (i + 1 >= argc) {
                errorf("--depth requires a non-negative number");
                return 2;
            }
            char *end = NULL;
            long value = strtol(argv[++i], &end, 10);
            if (!end || *end || value < 0 || value > 1000) {
                errorf("invalid depth '%s'", argv[i]);
                return 2;
            }
            max_depth = (int)value;
            continue;
        }
        if (!strncmp(arg, "--depth=", 8)) {
            char *end = NULL;
            long value = strtol(arg + 8, &end, 10);
            if (!end || *end || value < 0 || value > 1000) {
                errorf("invalid depth '%s'", arg + 8);
                return 2;
            }
            max_depth = (int)value;
            continue;
        }
        if (!strcmp(arg, "--no-default-features") || !strcmp(arg, "-n")) {
            opts.no_default_features = 1;
            continue;
        }
        if (!strcmp(arg, "--all-features")) {
            opts.all_features = 1;
            continue;
        }
        if (!strcmp(arg, "--features") || !strcmp(arg, "-f") || !strcmp(arg, "-nf")) {
            if (!strcmp(arg, "-nf")) opts.no_default_features = 1;
            if (i + 1 >= argc) {
                errorf("--features requires a value");
                return 2;
            }
            if (opts.feature_arg_count >= 32) {
                errorf("too many --features arguments");
                return 2;
            }
            opts.feature_args[opts.feature_arg_count++] = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--features=", 11)) {
            if (!arg[11]) {
                errorf("--features requires a value");
                return 2;
            }
            if (opts.feature_arg_count >= 32) {
                errorf("too many --features arguments");
                return 2;
            }
            opts.feature_args[opts.feature_arg_count++] = arg + 11;
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        errorf("unexpected argument '%s'", arg);
        return 2;
    }

    char error[512];
    char *local_root = cfpkg_find_package_root(error, sizeof(error));
    if (!local_root) {
        errorf("%s", error);
        return 1;
    }
    CfPkgManifest *local = NULL;
    if (load_manifest_at(local_root, &local, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(local_root);
        return 1;
    }
    char *local_abs = normalize_abs_path(local_root);
    if (!local_abs) {
        errorf("out of memory");
        cfpkg_manifest_free(local);
        free(local_root);
        return 1;
    }
    char *ws_root = NULL;
    CfPkgManifest *ws = NULL;
    int use_ws = 0;
    int status = 0;
    if (local->has_workspace && !local->has_package) {
        ws_root = dup_text(local_abs, strlen(local_abs));
        ws = local;
        local = NULL;
        use_ws = 1;
    } else if (opts.package) {
        char *discovered = discover_workspace_root(local_abs, local);
        if (discovered) {
            ws_root = discovered;
            if (load_manifest_at(ws_root, &ws, error, sizeof(error)) != 0) {
                errorf("%s", error);
                status = 1;
            } else {
                use_ws = 1;
            }
        } else if (local->has_package && local->name &&
                   !strcmp(local->name, opts.package)) {
            use_ws = 0;
        } else {
            errorf("package '%s' was not found in a workspace", opts.package);
            status = 1;
        }
    } else if (workspace_flag) {
        char *discovered = discover_workspace_root(local_abs, local);
        if (discovered) {
            ws_root = discovered;
            if (load_manifest_at(ws_root, &ws, error, sizeof(error)) != 0) {
                errorf("%s", error);
                status = 1;
            } else {
                use_ws = 1;
            }
        }
    }
    if (status == 0) {
        if (use_ws && ws) {
            if (opts.package) {
                char *member_dir = NULL;
                if (workspace_find_member(ws_root, ws, opts.package, ws_root,
                                          &member_dir, error,
                                          sizeof(error)) != 0) {
                    errorf("%s", error);
                    status = 1;
                } else {
                    status = tree_print_dir(member_dir, &opts, max_depth);
                    free(member_dir);
                }
            } else {
                char **members = NULL;
                size_t member_count = 0;
                if (workspace_select_dirs(ws_root, ws, workspace_flag ? 0 : 1,
                                          &members, &member_count, error,
                                          sizeof(error)) != 0) {
                    errorf("%s", error);
                    status = 1;
                }
                for (size_t i = 0; status == 0 && i < member_count; i++) {
                    if (i > 0) printf("\n");
                    status = tree_print_dir(members[i], &opts, max_depth);
                }
                for (size_t i = 0; i < member_count; i++) free(members[i]);
                free(members);
            }
        } else {
            status = tree_print_dir(local_root, &opts, max_depth);
        }
    }
    cfpkg_manifest_free(local);
    cfpkg_manifest_free(ws);
    free(ws_root);
    free(local_abs);
    free(local_root);
    return status;
}

/* ------------------------------------------------------------------ */
/* metadata                                                            */
/* ------------------------------------------------------------------ */

static void metadata_help(FILE *out) {
    fputs("Usage: cfpkg metadata [options]\n"
          "\n"
          "Print package and dependency metadata as JSON.\n"
          "\n"
          "Options:\n"
          "  --no-deps                 Omit dependency resolution and packages\n"
          "  --format-version <n>      Metadata format version (must be 1)\n"
          "  -h, --help                Show this help\n", out);
}

typedef struct {
    char *root;
    char *manifest_path;
    char *id;
    CfPkgManifest *manifest;
    int workspace_member;
} MetaPkg;

typedef struct {
    MetaPkg *items;
    size_t count;
    size_t cap;
} MetaPkgList;

static void meta_list_free(MetaPkgList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].root);
        free(list->items[i].manifest_path);
        free(list->items[i].id);
        cfpkg_manifest_free(list->items[i].manifest);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int meta_load_package(MetaPkgList *list, const char *dir,
                             int workspace_member, char *error,
                             size_t error_size) {
    char *root = normalize_abs_path(dir);
    if (!root) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (!strcmp(list->items[i].root, root)) {
            if (workspace_member) list->items[i].workspace_member = 1;
            free(root);
            return 0;
        }
    }
    CfPkgManifest *manifest = NULL;
    /* package_manifest_path also falls back to Cargo.toml, which needs
     * the Cargo loader instead of the native manifest parser. */
    char *mdir_path = join_path(root, cfpkg_manifest_name(root));
    if (!mdir_path) {
        free(root);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int has_cfabric = cfpkg_is_regular_file(mdir_path);
    int load_rc = has_cfabric
                      ? load_manifest_at(root, &manifest, error, error_size)
                      : cfpkg_load_crate_manifest(root, &manifest, error,
                                                  error_size);
    if (load_rc != 0) {
        free(mdir_path);
        free(root);
        return -1;
    }
    if (!manifest->has_package) {
        snprintf(error, error_size, "'%s' is not a package manifest", root);
        cfpkg_manifest_free(manifest);
        free(mdir_path);
        free(root);
        return -1;
    }
    char *manifest_path = has_cfabric ? mdir_path : join_path(root, "Cargo.toml");
    if (has_cfabric) mdir_path = NULL;
    free(mdir_path);
    CmdText id;
    memset(&id, 0, sizeof(id));
    if (!manifest_path ||
        cmd_text_append(&id, "path+file://%s#%s@%s", root, manifest->name,
                        manifest->version) != 0) {
        free(manifest_path);
        free(id.data);
        cfpkg_manifest_free(manifest);
        free(root);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    char *id_text = dup_text(id.data ? id.data : "", id.length);
    free(id.data);
    if (!id_text) {
        free(manifest_path);
        cfpkg_manifest_free(manifest);
        free(root);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        MetaPkg *grown = (MetaPkg *)realloc(list->items,
                                            cap * sizeof(*grown));
        if (!grown) {
            free(id_text);
            free(manifest_path);
            cfpkg_manifest_free(manifest);
            free(root);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        list->items = grown;
        list->cap = cap;
    }
    MetaPkg *pkg = &list->items[list->count++];
    pkg->root = root;
    pkg->manifest_path = manifest_path;
    pkg->id = id_text;
    pkg->manifest = manifest;
    pkg->workspace_member = workspace_member;
    return 0;
}

static size_t meta_find_by_root(const MetaPkgList *list, const char *root) {
    for (size_t i = 0; i < list->count; i++) {
        if (!strcmp(list->items[i].root, root)) return i;
    }
    return list->count;
}

static int json_quote(CmdText *out, const char *text) {
    if (cmd_text_append(out, "\"") != 0) return -1;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        int rc = 0;
        switch (*p) {
        case '"': rc = cmd_text_append(out, "\\\""); break;
        case '\\': rc = cmd_text_append(out, "\\\\"); break;
        case '\b': rc = cmd_text_append(out, "\\b"); break;
        case '\f': rc = cmd_text_append(out, "\\f"); break;
        case '\n': rc = cmd_text_append(out, "\\n"); break;
        case '\r': rc = cmd_text_append(out, "\\r"); break;
        case '\t': rc = cmd_text_append(out, "\\t"); break;
        default:
            if (*p < 0x20)
                rc = cmd_text_append(out, "\\u%04x", (unsigned)*p);
            else
                rc = cmd_text_append(out, "%c", (char)*p);
            break;
        }
        if (rc != 0) return -1;
    }
    return cmd_text_append(out, "\"");
}

static int json_indent(CmdText *out, int depth) {
    for (int i = 0; i < depth; i++)
        if (cmd_text_append(out, "  ") != 0) return -1;
    return 0;
}

static int json_string_or_null(CmdText *out, const char *text) {
    if (!text) return cmd_text_append(out, "null");
    return json_quote(out, text);
}

static char *meta_resolve_dep_root(const char *pkg_root,
                                   const CfPkgDependency *dep) {
    if (dep->path) return resolve_relative_path(pkg_root, dep->path);
    char *rk = NULL, *sk = NULL, *gu = NULL, *gr = NULL;
    char rerr[256];
    if (cfpkg_resolve_dependency(pkg_root, pkg_root, dep, &rk, &sk, &gu, &gr,
                                 rerr, sizeof(rerr)) != 0)
        return NULL;
    free(sk);
    free(gu);
    free(gr);
    return rk;
}

static int metadata_emit_dependency(CmdText *out, const MetaPkg *pkg,
                                    const CfPkgDependency *dep, int is_dev,
                                    int *first, char *error,
                                    size_t error_size) {
    char *path = meta_resolve_dep_root(pkg->root, dep);
    if (!path) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    if (!*first && cmd_text_append(out, ",\n") != 0) {
        free(path);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    *first = 0;
    if (json_indent(out, 4) != 0 ||
        cmd_text_append(out, "{\n") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"name\": ") != 0 ||
        json_quote(out, dep->package ? dep->package : dep->name) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"rename\": ") != 0 ||
        json_string_or_null(out, dep->package ? dep->name : NULL) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"req\": \"*\",\n") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"kind\": ") != 0 ||
        json_string_or_null(out, is_dev ? "dev" : NULL) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"optional\": %s,\n",
                       dep->optional ? "true" : "false") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"uses_default_features\": %s,\n",
                       dep->default_features ? "true" : "false") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"features\": [") != 0) {
        free(path);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < dep->feature_count; i++) {
        if ((i && cmd_text_append(out, ", ") != 0) ||
            json_quote(out, dep->features[i]) != 0) {
            free(path);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
    }
    if (cmd_text_append(out, "],\n") != 0 ||
        json_indent(out, 5) != 0 ||
        cmd_text_append(out, "\"path\": ") != 0 ||
        json_quote(out, path) != 0 ||
        cmd_text_append(out, "\n") != 0 ||
        json_indent(out, 4) != 0 ||
        cmd_text_append(out, "}") != 0) {
        free(path);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    free(path);
    return 0;
}

static int metadata_emit_include_dir(CmdText *out, const char *root, const char *dir, int *first) {
    if (!*dir) return 0;
    char *path = resolve_relative_path(root, dir);
    if (!path) return -1;
    int failed = cmd_text_append(out, *first ? "\"include_dirs\": [" : ", ") != 0 ||
                 json_quote(out, path) != 0;
    free(path);
    if (failed) return -1;
    *first = 0;
    return 0;
}

/* Native builds search [build] includes before profile flags. */
static int metadata_emit_analysis_options(CmdText *out, const MetaPkg *pkg) {
    const CfPkgManifest *m = pkg->manifest;
    const char *profiles[] = {"dev", "lsp", NULL};
    int first = 1, grow_buffers = 0;
    for (size_t i = 0; i < m->build_include_count; i++)
        if (metadata_emit_include_dir(out, pkg->root, m->build_includes[i], &first) != 0)
            return -1;
    for (size_t p = 0; profiles[p]; p++) {
        const CfPkgProfile *profile = cfpkg_manifest_find_profile(m, profiles[p]);
        if (!profile) continue;
        for (size_t i = 0; i < profile->flag_count; i++) {
            const char *flag = profile->flags[i];
            if (!strcmp(flag, "--grow-buffers")) grow_buffers = 1;
            if (strncmp(flag, "-I", 2)) continue;
            const char *dir = flag + 2;
            if (!*dir && i + 1 < profile->flag_count) dir = profile->flags[++i];
            if (metadata_emit_include_dir(out, pkg->root, dir, &first) != 0) return -1;
        }
    }
    if (!first && cmd_text_append(out, "],\n      ") != 0) return -1;
    return grow_buffers ? cmd_text_append(out, "\"grow_buffers\": true,\n      ") : 0;
}

static int metadata_emit_package(CmdText *out, const MetaPkg *pkg,
                                 char *error, size_t error_size) {
    const CfPkgManifest *m = pkg->manifest;
    if (json_indent(out, 2) != 0 ||
        cmd_text_append(out, "{\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "\"name\": ") != 0 ||
        json_quote(out, m->name) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "\"version\": ") != 0 ||
        json_quote(out, m->version) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "\"id\": ") != 0 ||
        json_quote(out, pkg->id) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "\"language\": ") != 0 ||
        json_quote(out, m->language) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "\"manifest_path\": ") != 0 ||
        json_quote(out, pkg->manifest_path) != 0 ||
        cmd_text_append(out, ",\n") != 0 ||
        json_indent(out, 3) != 0 ||
        metadata_emit_analysis_options(out, pkg) != 0 ||
        cmd_text_append(out, "\"targets\": [\n") != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int first_target = 1;
    if (m->has_lib) {
        char *src = join_path(pkg->root, m->lib_path);
        if (!src) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        if (json_indent(out, 4) != 0 ||
            cmd_text_append(out, "{\n") != 0 ||
            json_indent(out, 5) != 0 ||
            cmd_text_append(out, "\"name\": ") != 0 ||
            json_quote(out, m->lib_name) != 0 ||
            cmd_text_append(out, ",\n") != 0 ||
            json_indent(out, 5) != 0 ||
            cmd_text_append(out, "\"kind\": [\"lib\"],\n") != 0 ||
            json_indent(out, 5) != 0 ||
            cmd_text_append(out, "\"src_path\": ") != 0 ||
            json_quote(out, src) != 0 ||
            cmd_text_append(out, "\n") != 0 ||
            json_indent(out, 4) != 0 ||
            cmd_text_append(out, "}") != 0) {
            free(src);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        free(src);
        first_target = 0;
    }
    for (size_t i = 0; i < m->bin_count; i++) {
        char *src = join_path(pkg->root, m->bins[i].path);
        if (!src) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        if (!first_target && cmd_text_append(out, ",\n") != 0) {
            free(src);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        first_target = 0;
        if (json_indent(out, 4) != 0 ||
            cmd_text_append(out, "{\n") != 0 ||
            json_indent(out, 5) != 0 ||
            cmd_text_append(out, "\"name\": ") != 0 ||
            json_quote(out, m->bins[i].name) != 0 ||
            cmd_text_append(out, ",\n") != 0 ||
            json_indent(out, 5) != 0 ||
            cmd_text_append(out, "\"kind\": [\"bin\"],\n") != 0 ||
            json_indent(out, 5) != 0 ||
            cmd_text_append(out, "\"src_path\": ") != 0 ||
            json_quote(out, src) != 0 ||
            cmd_text_append(out, "\n") != 0 ||
            json_indent(out, 4) != 0 ||
            cmd_text_append(out, "}") != 0) {
            free(src);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        free(src);
    }
    if (cmd_text_append(out, "\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "],\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "\"features\": {") != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < m->feature_count; i++) {
        if ((i && cmd_text_append(out, ",") != 0) ||
            cmd_text_append(out, "\n") != 0 ||
            json_indent(out, 4) != 0 ||
            json_quote(out, m->features[i].name) != 0 ||
            cmd_text_append(out, ": [") != 0) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        const CfPkgFeature *f = &m->features[i];
        for (size_t j = 0; j < f->member_count + f->require_count; j++) {
            const char *member = j < f->member_count ? f->members[j]
                                                     : f->requires[j - f->member_count];
            if ((j && cmd_text_append(out, ", ") != 0) ||
                json_quote(out, member) != 0) {
                snprintf(error, error_size, "out of memory");
                return -1;
            }
        }
        if (cmd_text_append(out, "]") != 0) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
    }
    if (m->feature_count && cmd_text_append(out, "\n") != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    if (m->feature_count && json_indent(out, 3) != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    if (cmd_text_append(out, "},\n") != 0 ||
        json_indent(out, 3) != 0 ||
        cmd_text_append(out, "\"dependencies\": [") != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int first_dep = 1;
    for (size_t i = 0; i < m->dependency_count; i++) {
        if (metadata_emit_dependency(out, pkg, &m->dependencies[i], 0,
                                     &first_dep, error, error_size) != 0)
            return -1;
    }
    for (size_t i = 0; i < m->dev_dependency_count; i++) {
        if (metadata_emit_dependency(out, pkg, &m->dev_dependencies[i], 1,
                                     &first_dep, error, error_size) != 0)
            return -1;
    }
    if (!first_dep && cmd_text_append(out, "\n") != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    if ((!first_dep && json_indent(out, 3) != 0) ||
        cmd_text_append(out, "]\n") != 0 ||
        json_indent(out, 2) != 0 ||
        cmd_text_append(out, "}") != 0) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    return 0;
}

int cfpkg_cmd_metadata(int argc, char **argv) {
    int no_deps = 0;
    long format_version = 1;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            metadata_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "--no-deps")) {
            no_deps = 1;
            continue;
        }
        if (!strcmp(arg, "--format-version")) {
            if (i + 1 >= argc) {
                errorf("--format-version requires a value");
                return 2;
            }
            char *end = NULL;
            format_version = strtol(argv[++i], &end, 10);
            if (!end || *end) {
                errorf("invalid metadata format version '%s'", argv[i]);
                return 2;
            }
            continue;
        }
        if (!strncmp(arg, "--format-version=", 17)) {
            char *end = NULL;
            format_version = strtol(arg + 17, &end, 10);
            if (!end || *end) {
                errorf("invalid metadata format version '%s'", arg + 17);
                return 2;
            }
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        errorf("unexpected argument '%s'", arg);
        return 2;
    }
    if (format_version != 1) {
        errorf("unsupported metadata format version %ld", format_version);
        return 1;
    }
    char error[512];
    char *local_root = cfpkg_find_package_root(error, sizeof(error));
    if (!local_root) {
        errorf("%s", error);
        return 1;
    }
    CfPkgManifest *local = NULL;
    if (load_manifest_at(local_root, &local, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(local_root);
        return 1;
    }
    char *local_abs = normalize_abs_path(local_root);
    if (!local_abs) {
        errorf("out of memory");
        cfpkg_manifest_free(local);
        free(local_root);
        return 1;
    }
    char *ws_root = discover_workspace_root(local_abs, local);
    if (!ws_root) ws_root = dup_text(local_abs, strlen(local_abs));
    if (!ws_root) {
        errorf("out of memory");
        cfpkg_manifest_free(local);
        free(local_abs);
        free(local_root);
        return 1;
    }
    CfPkgManifest *ws_manifest = NULL;
    int status = 1;
    MetaPkgList packages;
    memset(&packages, 0, sizeof(packages));
    if (load_manifest_at(ws_root, &ws_manifest, error, sizeof(error)) != 0) {
        errorf("%s", error);
        goto metadata_cleanup;
    }
    if (ws_manifest->has_workspace) {
        char **member_dirs = NULL;
        size_t member_count = 0;
        if (expand_workspace_members(ws_root, ws_manifest, &member_dirs,
                                     &member_count, error, sizeof(error)) != 0) {
            errorf("%s", error);
            goto metadata_cleanup;
        }
        if (ws_manifest->has_package &&
            meta_load_package(&packages, ws_root, 1, error,
                              sizeof(error)) != 0) {
            errorf("%s", error);
            for (size_t i = 0; i < member_count; i++) free(member_dirs[i]);
            free(member_dirs);
            goto metadata_cleanup;
        }
        for (size_t i = 0; i < member_count; i++) {
            if (meta_load_package(&packages, member_dirs[i], 1, error,
                                  sizeof(error)) != 0) {
                errorf("%s", error);
                for (size_t j = i; j < member_count; j++) free(member_dirs[j]);
                free(member_dirs);
                goto metadata_cleanup;
            }
        }
        for (size_t i = 0; i < member_count; i++) free(member_dirs[i]);
        free(member_dirs);
    } else {
        if (meta_load_package(&packages, ws_root, 1, error,
                              sizeof(error)) != 0) {
            errorf("%s", error);
            goto metadata_cleanup;
        }
    }
    if (!no_deps) {
        for (size_t i = 0; i < packages.count; i++) {
            CfPkgManifest *m = packages.items[i].manifest;
            const char *pkg_root = packages.items[i].root;
            for (int table = 0; table < 2; table++) {
                const CfPkgDependency *deps =
                    table == 0 ? m->dependencies : m->dev_dependencies;
                size_t count = table == 0 ? m->dependency_count
                                          : m->dev_dependency_count;
                for (size_t j = 0; j < count; j++) {
                    char *dep_root = NULL, *src_kind = NULL, *git_url = NULL,
                         *git_rev = NULL;
                    char rerr[256];
                    if (cfpkg_resolve_dependency(pkg_root, pkg_root, &deps[j],
                                                 &dep_root, &src_kind,
                                                 &git_url, &git_rev, rerr,
                                                 sizeof(rerr)) != 0) {
                        errorf("dependency '%s': %s", deps[j].name, rerr);
                        goto metadata_cleanup;
                    }
                    free(src_kind);
                    free(git_url);
                    free(git_rev);
                    if (meta_load_package(&packages, dep_root, 0, error,
                                          sizeof(error)) != 0) {
                        errorf("%s", error);
                        free(dep_root);
                        goto metadata_cleanup;
                    }
                    free(dep_root);
                }
            }
        }
    }

    CmdText out;
    memset(&out, 0, sizeof(out));
    int emit_ok = 1;
    if (cmd_text_append(&out, "{\n") != 0 ||
        json_indent(&out, 1) != 0 ||
        cmd_text_append(&out, "\"packages\": [") != 0) {
        emit_ok = 0;
    }
    for (size_t i = 0; emit_ok && i < packages.count; i++) {
        if ((i && cmd_text_append(&out, ",\n") != 0) ||
            cmd_text_append(&out, "\n") != 0 ||
            metadata_emit_package(&out, &packages.items[i], error,
                                  sizeof(error)) != 0)
            emit_ok = 0;
    }
    if (emit_ok) {
        if ((packages.count && cmd_text_append(&out, "\n") != 0) ||
            json_indent(&out, 1) != 0 ||
            cmd_text_append(&out, "],\n") != 0 ||
            json_indent(&out, 1) != 0 ||
            cmd_text_append(&out, "\"workspace_members\": [") != 0)
            emit_ok = 0;
    }
    if (emit_ok) {
        int first_member = 1;
        for (size_t i = 0; i < packages.count; i++) {
            if (!packages.items[i].workspace_member) continue;
            if ((!first_member && cmd_text_append(&out, ", ") != 0) ||
                json_quote(&out, packages.items[i].id) != 0) {
                emit_ok = 0;
                break;
            }
            first_member = 0;
        }
    }
    if (emit_ok) {
        if (cmd_text_append(&out, "],\n") != 0 ||
            json_indent(&out, 1) != 0 ||
            cmd_text_append(&out, "\"workspace_root\": ") != 0 ||
            json_quote(&out, ws_root) != 0 ||
            cmd_text_append(&out, ",\n") != 0 ||
            json_indent(&out, 1) != 0 ||
            cmd_text_append(&out, "\"target_directory\": ") != 0) {
            emit_ok = 0;
        }
    }
    if (emit_ok) {
        char *target_dir = join_path(ws_root, "target");
        if (!target_dir) {
            emit_ok = 0;
        } else {
            if (json_quote(&out, target_dir) != 0) emit_ok = 0;
            free(target_dir);
        }
    }
    if (emit_ok) {
        if (cmd_text_append(&out, ",\n") != 0 ||
            json_indent(&out, 1) != 0 ||
            cmd_text_append(&out, "\"version\": 1,\n") != 0 ||
            json_indent(&out, 1) != 0 ||
            cmd_text_append(&out, "\"cfpkg_version\": ") != 0 ||
            json_quote(&out, CFPKG_VERSION) != 0 ||
            cmd_text_append(&out, ",\n") != 0 ||
            json_indent(&out, 1) != 0 ||
            cmd_text_append(&out, "\"resolve\": ") != 0)
            emit_ok = 0;
    }
    if (emit_ok) {
        if (no_deps) {
            if (cmd_text_append(&out, "null\n") != 0) emit_ok = 0;
        } else {
            if (cmd_text_append(&out, "{\n") != 0 ||
                json_indent(&out, 2) != 0 ||
                cmd_text_append(&out, "\"root\": ") != 0)
                emit_ok = 0;
            if (emit_ok) {
                const char *root_id = NULL;
                if (local->has_package) {
                    size_t idx = meta_find_by_root(&packages, local_abs);
                    if (idx < packages.count) root_id = packages.items[idx].id;
                }
                if (json_string_or_null(&out, root_id) != 0 ||
                    cmd_text_append(&out, ",\n") != 0 ||
                    json_indent(&out, 2) != 0 ||
                    cmd_text_append(&out, "\"nodes\": [") != 0)
                    emit_ok = 0;
            }
            for (size_t i = 0; emit_ok && i < packages.count; i++) {
                MetaPkg *pkg = &packages.items[i];
                const CfPkgManifest *m = pkg->manifest;
                if ((i && cmd_text_append(&out, ",\n") != 0) ||
                    cmd_text_append(&out, "\n") != 0 ||
                    json_indent(&out, 3) != 0 ||
                    cmd_text_append(&out, "{\n") != 0 ||
                    json_indent(&out, 4) != 0 ||
                    cmd_text_append(&out, "\"id\": ") != 0 ||
                    json_quote(&out, pkg->id) != 0 ||
                    cmd_text_append(&out, ",\n") != 0 ||
                    json_indent(&out, 4) != 0 ||
                    cmd_text_append(&out, "\"dependencies\": [") != 0) {
                    emit_ok = 0;
                    break;
                }
                int first_dep = 1;
                for (int table = 0; emit_ok && table < 2; table++) {
                    const CfPkgDependency *deps =
                        table == 0 ? m->dependencies : m->dev_dependencies;
                    size_t count = table == 0 ? m->dependency_count
                                              : m->dev_dependency_count;
                    for (size_t j = 0; emit_ok && j < count; j++) {
                        char *dep_root = meta_resolve_dep_root(pkg->root,
                                                               &deps[j]);
                        if (!dep_root) {
                            emit_ok = 0;
                            break;
                        }
                        size_t idx = meta_find_by_root(&packages, dep_root);
                        free(dep_root);
                        if (idx >= packages.count) continue;
                        int duplicate = 0;
                        for (int t2 = 0; t2 <= table && !duplicate; t2++) {
                            const CfPkgDependency *d2 =
                                t2 == 0 ? m->dependencies
                                        : m->dev_dependencies;
                            size_t c2 = t2 == 0 ? m->dependency_count
                                                : m->dev_dependency_count;
                            size_t limit = (t2 == table) ? j : c2;
                            for (size_t k2 = 0; k2 < limit; k2++) {
                                char *r2 = meta_resolve_dep_root(pkg->root,
                                                                 &d2[k2]);
                                if (!r2) continue;
                                size_t i2 = meta_find_by_root(&packages, r2);
                                free(r2);
                                if (i2 == idx) {
                                    duplicate = 1;
                                    break;
                                }
                            }
                        }
                        if (duplicate) continue;
                        if (!first_dep &&
                            cmd_text_append(&out, ", ") != 0) {
                            emit_ok = 0;
                            break;
                        }
                        first_dep = 0;
                        if (json_quote(&out, packages.items[idx].id) != 0)
                            emit_ok = 0;
                    }
                }
                if (!emit_ok) break;
                if (cmd_text_append(&out, "],\n") != 0 ||
                    json_indent(&out, 4) != 0 ||
                    cmd_text_append(&out, "\"features\": [") != 0) {
                    emit_ok = 0;
                    break;
                }
                PackageActivation act;
                char act_error[256];
                int have_act = resolve_package_activation(
                                   m, NULL, 0, 1, 0, &act, act_error,
                                   sizeof(act_error)) == 0;
                for (size_t f = 0; have_act && f < act.feature_count; f++) {
                    if ((f && cmd_text_append(&out, ", ") != 0) ||
                        json_quote(&out, act.features[f]) != 0) {
                        emit_ok = 0;
                        break;
                    }
                }
                if (!emit_ok) break;
                if (cmd_text_append(&out, "]\n") != 0 ||
                    json_indent(&out, 3) != 0 ||
                    cmd_text_append(&out, "}") != 0) {
                    emit_ok = 0;
                    break;
                }
            }
            if (emit_ok) {
                if ((packages.count && cmd_text_append(&out, "\n") != 0) ||
                    json_indent(&out, 2) != 0 ||
                    cmd_text_append(&out, "]\n") != 0 ||
                    json_indent(&out, 1) != 0 ||
                    cmd_text_append(&out, "}\n") != 0)
                    emit_ok = 0;
            }
        }
    }
    if (emit_ok) {
        if (cmd_text_append(&out, "}\n") != 0) emit_ok = 0;
    }
    if (!emit_ok) {
        errorf("out of memory");
        free(out.data);
        goto metadata_cleanup;
    }
    fputs(out.data ? out.data : "", stdout);
    free(out.data);
    status = 0;

metadata_cleanup:
    cfpkg_manifest_free(ws_manifest);
    meta_list_free(&packages);
    free(ws_root);
    cfpkg_manifest_free(local);
    free(local_abs);
    free(local_root);
    return status;
}

/* ------------------------------------------------------------------ */
/* add / remove                                                        */
/* ------------------------------------------------------------------ */

static void add_help(FILE *out) {
    fputs("Usage: cfpkg add <dependency> --path <path> [options]\n"
          "\n"
          "Add or update a path dependency in cfpkg.toml.\n"
          "\n"
          "Options:\n"
          "  --path <path>             Path to the local dependency package\n"
          "  --dev                     Add to [dev-dependencies]\n"
          "  --optional                Mark the dependency optional\n"
          "  -n, --no-default-features     Disable dependency default features\n"
          "  -nf <list>                Combine -n and -f <list>\n"
          "  -f, --features <list>         Enable dependency features\n"
          "  --package <name>          Real package name for a renamed dependency\n"
          "  -h, --help                Show this help\n", out);
}

static void remove_help(FILE *out) {
    fputs("Usage: cfpkg remove <dependency> [--dev]\n"
          "\n"
          "Remove a dependency from cfpkg.toml.\n"
          "\n"
          "Options:\n"
          "  --dev       Remove from [dev-dependencies]\n"
          "  -h, --help  Show this help\n", out);
}

typedef struct {
    const char *ptr;
    size_t len;
} TextLine;

static void text_trim(const char *ptr, size_t len, size_t *start, size_t *end) {
    size_t s = 0;
    while (s < len && (ptr[s] == ' ' || ptr[s] == '\t' ||
                       ptr[s] == '\r' || ptr[s] == '\n'))
        s++;
    size_t e = len;
    while (e > s && (ptr[e - 1] == ' ' || ptr[e - 1] == '\t' ||
                     ptr[e - 1] == '\r' || ptr[e - 1] == '\n'))
        e--;
    *start = s;
    *end = e;
}

static int line_is_table(const char *ptr, size_t len, const char *table) {
    size_t s, e;
    text_trim(ptr, len, &s, &e);
    if (e <= s || ptr[s] != '[' || ptr[e - 1] != ']') return 0;
    s++;
    e--;
    while (s < e && (ptr[s] == ' ' || ptr[s] == '\t')) s++;
    while (e > s && (ptr[e - 1] == ' ' || ptr[e - 1] == '\t')) e--;
    size_t tlen = strlen(table);
    return e - s == tlen && !memcmp(ptr + s, table, tlen);
}

static int line_is_any_table(const char *ptr, size_t len) {
    size_t s, e;
    text_trim(ptr, len, &s, &e);
    return e > s && ptr[s] == '[';
}

static int line_is_dep_key(const char *ptr, size_t len, const char *name) {
    size_t s = 0;
    while (s < len && (ptr[s] == ' ' || ptr[s] == '\t')) s++;
    if (s < len && ptr[s] == '#') return 0;
    size_t nlen = strlen(name);
    if (len - s < nlen || memcmp(ptr + s, name, nlen) != 0) return 0;
    if (s + nlen >= len) return 0;
    char next = ptr[s + nlen];
    return next == '=' || next == ' ' || next == '\t';
}

static int manifest_edit_dependency(const char *source, size_t source_len,
                                    const char *table, const char *dep_name,
                                    const char *replacement, int add,
                                    int *updated_out, char **out_text,
                                    size_t *out_length, char *error,
                                    size_t error_size) {
    TextLine *lines = NULL;
    size_t line_count = 0, line_cap = 0;
    const char *cursor = source;
    const char *end = source + source_len;
    while (cursor < end) {
        const char *nl = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t len = nl ? (size_t)(nl - cursor + 1) : (size_t)(end - cursor);
        if (line_count == line_cap) {
            size_t cap = line_cap ? line_cap * 2 : 32;
            TextLine *grown = (TextLine *)realloc(lines,
                                                  cap * sizeof(*grown));
            if (!grown) {
                free(lines);
                snprintf(error, error_size, "out of memory");
                return -1;
            }
            lines = grown;
            line_cap = cap;
        }
        lines[line_count].ptr = cursor;
        lines[line_count].len = len;
        line_count++;
        cursor += len;
    }
    size_t header = line_count;
    size_t section_end = line_count;
    for (size_t i = 0; i < line_count; i++) {
        if (line_is_table(lines[i].ptr, lines[i].len, table)) {
            header = i;
            break;
        }
    }
    if (header < line_count) {
        section_end = line_count;
        for (size_t i = header + 1; i < line_count; i++) {
            if (line_is_any_table(lines[i].ptr, lines[i].len)) {
                section_end = i;
                break;
            }
        }
    }
    size_t match = line_count;
    if (header < line_count) {
        for (size_t i = header + 1; i < section_end; i++) {
            if (line_is_dep_key(lines[i].ptr, lines[i].len, dep_name)) {
                match = i;
                break;
            }
        }
    }
    if (!add && match == line_count) {
        free(lines);
        snprintf(error, error_size, "dependency '%s' not found in [%s]",
                 dep_name, table);
        return -1;
    }
    if (updated_out) *updated_out = (add && match < line_count) ? 1 : 0;
    CmdText text;
    memset(&text, 0, sizeof(text));
    size_t replacement_len = strlen(replacement);
    int needs_newline = replacement_len == 0 ||
                        replacement[replacement_len - 1] != '\n';
    int done = 0;
    if (header == line_count) {
        if (cmd_text_append(&text, "%.*s", (int)source_len, source) != 0) {
            free(lines);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        if (text.length && text.data[text.length - 1] != '\n') {
            if (cmd_text_append(&text, "\n") != 0) goto oom;
        }
        if (cmd_text_append(&text, "\n[%s]\n", table) != 0 ||
            cmd_text_append(&text, "%s", replacement) != 0 ||
            (needs_newline && cmd_text_append(&text, "\n") != 0))
            goto oom;
    } else {
        for (size_t i = 0; i < line_count; i++) {
            if (add && match == line_count && !done && i == section_end) {
                if (text.length && text.data[text.length - 1] != '\n') {
                    if (cmd_text_append(&text, "\n") != 0) goto oom;
                }
                if (cmd_text_append(&text, "%s", replacement) != 0 ||
                    (needs_newline &&
                     cmd_text_append(&text, "\n") != 0))
                    goto oom;
                done = 1;
            }
            if (i == match) {
                if (add) {
                    if (cmd_text_append(&text, "%s", replacement) != 0 ||
                        (needs_newline &&
                         cmd_text_append(&text, "\n") != 0))
                        goto oom;
                }
                continue;
            }
            if (cmd_text_append(&text, "%.*s", (int)lines[i].len,
                                lines[i].ptr) != 0)
                goto oom;
        }
        if (add && match == line_count && !done) {
            if (text.length && text.data[text.length - 1] != '\n') {
                if (cmd_text_append(&text, "\n") != 0) goto oom;
            }
            if (cmd_text_append(&text, "%s", replacement) != 0 ||
                (needs_newline && cmd_text_append(&text, "\n") != 0))
                goto oom;
        }
    }
    free(lines);
    if (!text.data) {
        text.data = dup_text("", 0);
        if (!text.data) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
    }
    *out_text = text.data;
    *out_length = text.length;
    return 0;

oom:
    free(lines);
    free(text.data);
    snprintf(error, error_size, "out of memory");
    return -1;
}

static int valid_feature_name_text(const char *name, size_t len) {
    if (!len || len > 64) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static int manifest_find_dep_table(const CfPkgManifest *manifest,
                                   const char *name, int *in_dev) {
    for (size_t i = 0; i < manifest->dependency_count; i++) {
        if (!strcmp(manifest->dependencies[i].name, name)) {
            *in_dev = 0;
            return 1;
        }
    }
    for (size_t i = 0; i < manifest->dev_dependency_count; i++) {
        if (!strcmp(manifest->dev_dependencies[i].name, name)) {
            *in_dev = 1;
            return 1;
        }
    }
    return 0;
}

int cfpkg_cmd_add(int argc, char **argv) {
    const char *dep_name = NULL;
    const char *path_arg = NULL;
    const char *package_real = NULL;
    const char *feature_args[32];
    size_t feature_arg_count = 0;
    int dev = 0, optional = 0, no_default = 0;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            add_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "--path")) {
            if (i + 1 >= argc) {
                errorf("--path requires a value");
                return 2;
            }
            path_arg = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--path=", 7)) {
            path_arg = arg + 7;
            continue;
        }
        if (!strcmp(arg, "--dev")) {
            dev = 1;
            continue;
        }
        if (!strcmp(arg, "--optional")) {
            optional = 1;
            continue;
        }
        if (!strcmp(arg, "--no-default-features") || !strcmp(arg, "-n")) {
            no_default = 1;
            continue;
        }
        if (!strcmp(arg, "--package")) {
            if (i + 1 >= argc) {
                errorf("--package requires a name");
                return 2;
            }
            package_real = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--package=", 10)) {
            package_real = arg + 10;
            continue;
        }
        if (!strcmp(arg, "--features") || !strcmp(arg, "-f") || !strcmp(arg, "-nf")) {
            if (!strcmp(arg, "-nf")) no_default = 1;
            if (i + 1 >= argc) {
                errorf("--features requires a value");
                return 2;
            }
            if (feature_arg_count >= 32) {
                errorf("too many --features arguments");
                return 2;
            }
            feature_args[feature_arg_count++] = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--features=", 11)) {
            if (feature_arg_count >= 32) {
                errorf("too many --features arguments");
                return 2;
            }
            feature_args[feature_arg_count++] = arg + 11;
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        if (dep_name) {
            errorf("unexpected argument '%s'", arg);
            return 2;
        }
        dep_name = arg;
    }
    if (!dep_name) {
        errorf("missing dependency name");
        return 2;
    }
    if (!path_arg || !path_arg[0]) {
        errorf("missing --path <path> for dependency '%s'", dep_name);
        return 2;
    }
    if (!cfpkg_valid_package_name(dep_name)) {
        errorf("invalid dependency name '%s'", dep_name);
        return 2;
    }
    if (package_real && !cfpkg_valid_package_name(package_real)) {
        errorf("invalid package name '%s'", package_real);
        return 2;
    }
    char error[512];
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    char *root_abs = normalize_abs_path(root);
    if (!root_abs) {
        errorf("out of memory");
        free(root);
        return 1;
    }
    CfPkgManifest *manifest = NULL;
    if (load_manifest_at(root_abs, &manifest, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(root_abs);
        free(root);
        return 1;
    }
    if (!manifest->has_package) {
        errorf("no package manifest found in '%s'", root_abs);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    int existing_dev = 0;
    if (manifest_find_dep_table(manifest, dep_name, &existing_dev)) {
        if (existing_dev != dev) {
            errorf("dependency '%s' already exists in [%s]",
                   dep_name, existing_dev ? "dev-dependencies" : "dependencies");
            cfpkg_manifest_free(manifest);
            free(root_abs);
            free(root);
            return 1;
        }
    }
    char *target_abs = normalize_abs_path(path_arg);
    if (!target_abs) {
        errorf("out of memory");
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    if (!cfpkg_is_directory(target_abs)) {
        errorf("dependency path '%s' is not a directory", path_arg);
        free(target_abs);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    CfPkgManifest *dep_manifest = NULL;
    if (load_manifest_at(target_abs, &dep_manifest, error, sizeof(error)) != 0) {
        errorf("cannot load dependency manifest: %s", error);
        free(target_abs);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    if (!dep_manifest->has_package) {
        errorf("dependency manifest in '%s' is not a package", target_abs);
        cfpkg_manifest_free(dep_manifest);
        free(target_abs);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    if (package_real) {
        if (strcmp(dep_manifest->name, package_real) != 0) {
            errorf("--package '%s' does not match dependency package '%s'",
                   package_real, dep_manifest->name);
            cfpkg_manifest_free(dep_manifest);
            free(target_abs);
            cfpkg_manifest_free(manifest);
            free(root_abs);
            free(root);
            return 1;
        }
    } else if (strcmp(dep_manifest->name, dep_name) != 0) {
        errorf("dependency package is named '%s', not '%s' (use --package %s to rename)",
               dep_manifest->name, dep_name, dep_manifest->name);
        cfpkg_manifest_free(dep_manifest);
        free(target_abs);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    cfpkg_manifest_free(dep_manifest);
    char *rel_path = path_relative_to(root_abs, target_abs);
    free(target_abs);
    if (!rel_path) {
        errorf("out of memory");
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    CmdText line;
    memset(&line, 0, sizeof(line));
    int line_ok = 1;
    if (cmd_text_append(&line, "%s = { path = ", dep_name) != 0 ||
        cmd_text_append_quoted(&line, rel_path) != 0)
        line_ok = 0;
    if (line_ok && package_real && strcmp(package_real, dep_name) != 0) {
        if (cmd_text_append(&line, ", package = ") != 0 ||
            cmd_text_append_quoted(&line, package_real) != 0)
            line_ok = 0;
    }
    if (line_ok && optional) {
        if (cmd_text_append(&line, ", optional = true") != 0) line_ok = 0;
    }
    if (line_ok && no_default) {
        if (cmd_text_append(&line, ", default-features = false") != 0)
            line_ok = 0;
    }
    if (line_ok && feature_arg_count) {
        if (cmd_text_append(&line, ", features = [") != 0) line_ok = 0;
        int first_feature = 1;
        for (size_t a = 0; a < feature_arg_count && line_ok; a++) {
            const char *text = feature_args[a];
            while (*text) {
                while (*text == ',' || *text == ' ' || *text == '\t') text++;
                if (!*text) break;
                const char *start = text;
                while (*text && *text != ',' && *text != ' ' && *text != '\t')
                    text++;
                size_t flen = (size_t)(text - start);
                if (!valid_feature_name_text(start, flen)) {
                    errorf("invalid feature name '%.*s'", (int)flen, start);
                    line_ok = 0;
                    break;
                }
                if (!first_feature &&
                    cmd_text_append(&line, ", ") != 0) {
                    line_ok = 0;
                    break;
                }
                if (cmd_text_append(&line, "\"%.*s\"", (int)flen, start) != 0) {
                    line_ok = 0;
                    break;
                }
                first_feature = 0;
            }
        }
        if (line_ok && cmd_text_append(&line, "]") != 0) line_ok = 0;
    }
    if (line_ok && cmd_text_append(&line, " }\n") != 0) line_ok = 0;
    free(rel_path);
    if (!line_ok || !line.data) {
        errorf("out of memory");
        free(line.data);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    char *manifest_path = package_manifest_path(root_abs);
    char *source = NULL;
    size_t source_len = 0;
    if (!manifest_path ||
        cfpkg_read_file(manifest_path, &source, &source_len, error,
                        sizeof(error)) != 0) {
        errorf("%s", manifest_path ? error : "out of memory");
        free(manifest_path);
        free(line.data);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    const char *table = dev ? "dev-dependencies" : "dependencies";
    char *new_text = NULL;
    size_t new_len = 0;
    int updated = 0;
    if (manifest_edit_dependency(source, source_len, table, dep_name,
                                 line.data, 1, &updated, &new_text, &new_len,
                                 error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(source);
        free(manifest_path);
        free(line.data);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    CfPkgManifest *check = NULL;
    CfPkgManifestError merr;
    if (cfpkg_manifest_parse(new_text, new_len, &check, &merr) != 0) {
        errorf("%s validation failed: %s", manifest_path, merr.message);
        cfpkg_manifest_free(check);
        free(new_text);
        free(source);
        free(manifest_path);
        free(line.data);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    cfpkg_manifest_free(check);
    if (cfpkg_write_file(manifest_path, new_text, new_len, error,
                         sizeof(error)) != 0) {
        errorf("%s", error);
        free(new_text);
        free(source);
        free(manifest_path);
        free(line.data);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    if (updated)
        printf("Updated %s in [%s]\n", dep_name, table);
    else
        printf("Added %s to [%s]\n", dep_name, table);
    free(new_text);
    free(source);
    free(manifest_path);
    free(line.data);
    cfpkg_manifest_free(manifest);
    free(root_abs);
    free(root);
    return 0;
}

int cfpkg_cmd_remove(int argc, char **argv) {
    const char *dep_name = NULL;
    int dev = 0;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            remove_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "--dev")) {
            dev = 1;
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        if (dep_name) {
            errorf("unexpected argument '%s'", arg);
            return 2;
        }
        dep_name = arg;
    }
    if (!dep_name) {
        errorf("missing dependency name");
        return 2;
    }
    char error[512];
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    char *root_abs = normalize_abs_path(root);
    if (!root_abs) {
        errorf("out of memory");
        free(root);
        return 1;
    }
    CfPkgManifest *manifest = NULL;
    if (load_manifest_at(root_abs, &manifest, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(root_abs);
        free(root);
        return 1;
    }
    if (!manifest->has_package) {
        errorf("no package manifest found in '%s'", root_abs);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    const char *table = dev ? "dev-dependencies" : "dependencies";
    int in_dev = 0;
    if (!manifest_find_dep_table(manifest, dep_name, &in_dev) ||
        in_dev != dev) {
        errorf("dependency '%s' not found in [%s]", dep_name, table);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    for (size_t i = 0; i < manifest->feature_count; i++) {
        const CfPkgFeature *feat = &manifest->features[i];
        for (size_t j = 0; j < feat->member_count; j++) {
            const char *member = feat->members[j];
            int references = 0;
            if (!strncmp(member, "dep:", 4))
                references = !strcmp(member + 4, dep_name);
            else {
                const char *slash = strchr(member, '/');
                if (slash) {
                    size_t len = (size_t)(slash - member);
                    references = len == strlen(dep_name) &&
                                 !memcmp(member, dep_name, len);
                } else if (!strcmp(member, dep_name)) {
                    int is_feature = 0;
                    for (size_t k = 0; k < manifest->feature_count; k++) {
                        if (!strcmp(manifest->features[k].name, member)) {
                            is_feature = 1;
                            break;
                        }
                    }
                    references = !is_feature;
                }
            }
            if (references) {
                errorf("dependency '%s' is referenced by feature '%s' (remove the reference first)",
                       dep_name, feat->name);
                cfpkg_manifest_free(manifest);
                free(root_abs);
                free(root);
                return 1;
            }
        }
    }
    char *manifest_path = package_manifest_path(root_abs);
    char *source = NULL;
    size_t source_len = 0;
    if (!manifest_path ||
        cfpkg_read_file(manifest_path, &source, &source_len, error,
                        sizeof(error)) != 0) {
        errorf("%s", manifest_path ? error : "out of memory");
        free(manifest_path);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    char *new_text = NULL;
    size_t new_len = 0;
    int updated = 0;
    if (manifest_edit_dependency(source, source_len, table, dep_name, "", 0,
                                 &updated, &new_text, &new_len, error,
                                 sizeof(error)) != 0) {
        errorf("%s", error);
        free(source);
        free(manifest_path);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    CfPkgManifest *check = NULL;
    CfPkgManifestError merr;
    if (cfpkg_manifest_parse(new_text, new_len, &check, &merr) != 0) {
        errorf("%s validation failed: %s", manifest_path, merr.message);
        cfpkg_manifest_free(check);
        free(new_text);
        free(source);
        free(manifest_path);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    cfpkg_manifest_free(check);
    if (cfpkg_write_file(manifest_path, new_text, new_len, error,
                         sizeof(error)) != 0) {
        errorf("%s", error);
        free(new_text);
        free(source);
        free(manifest_path);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    printf("Removed %s from [%s]\n", dep_name, table);
    free(new_text);
    free(source);
    free(manifest_path);
    cfpkg_manifest_free(manifest);
    free(root_abs);
    free(root);
    return 0;
}

/* ------------------------------------------------------------------ */
/* package                                                             */
/* ------------------------------------------------------------------ */

static void package_help(FILE *out) {
    fputs("Usage: cfpkg package [options]\n"
          "\n"
          "Create a deterministic source archive for a package or workspace.\n"
          "Transitive path dependencies are bundled under vendor/.\n"
          "\n"
          "Options:\n"
          "  --list                    List files that would be packaged\n"
          "  --output <path>           Write the archive to <path>\n"
          "  --verify                  Extract the archive and run cfpkg check\n"
          "  -h, --help                Show this help\n", out);
}

typedef struct {
    char *rel;
    int is_dir;
} PkgEntry;

typedef struct {
    PkgEntry *items;
    size_t count;
    size_t cap;
} PkgEntryList;

static void pkg_entries_free(PkgEntryList *list) {
    for (size_t i = 0; i < list->count; i++) free(list->items[i].rel);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int pkg_entries_add(PkgEntryList *list, const char *rel, int is_dir) {
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 16;
        PkgEntry *grown = (PkgEntry *)realloc(list->items,
                                              cap * sizeof(*grown));
        if (!grown) return -1;
        list->items = grown;
        list->cap = cap;
    }
    char *copy = dup_text(rel, strlen(rel));
    if (!copy) return -1;
    list->items[list->count].rel = copy;
    list->items[list->count].is_dir = is_dir;
    list->count++;
    return 0;
}

static int package_collect_walk(const char *root_abs, const char *rel,
                                const char *exclude_abs, PkgEntryList *list,
                                char *error, size_t error_size) {
    char *dir_abs = rel[0] ? join_path(root_abs, rel)
                           : dup_text(root_abs, strlen(root_abs));
    if (!dir_abs) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    DIR *dir = opendir(dir_abs);
    if (!dir) {
        snprintf(error, error_size, "cannot open directory '%s': %s", dir_abs,
                 strerror(errno));
        free(dir_abs);
        return -1;
    }
    DirList names;
    memset(&names, 0, sizeof(names));
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (!rel[0] &&
            (!strcmp(entry->d_name, "target") ||
             !strcmp(entry->d_name, "cfpkg.lock") ||
             !strcmp(entry->d_name, ".git")))
            continue;
        if (dirlist_add(&names, entry->d_name) != 0) {
            snprintf(error, error_size, "out of memory");
            dirlist_free(&names);
            closedir(dir);
            free(dir_abs);
            return -1;
        }
    }
    closedir(dir);
    dirlist_sort(&names);
    int status = 0;
    for (size_t i = 0; i < names.count && status == 0; i++) {
        char *child_rel = rel[0] ? join_path(rel, names.items[i])
                                 : dup_text(names.items[i],
                                            strlen(names.items[i]));
        char *child_abs = join_path(dir_abs, names.items[i]);
        if (!child_rel || !child_abs) {
            snprintf(error, error_size, "out of memory");
            free(child_rel);
            free(child_abs);
            status = -1;
            break;
        }
        if (exclude_abs && !strcmp(child_abs, exclude_abs)) {
            free(child_rel);
            free(child_abs);
            continue;
        }
        struct stat st;
        if (lstat(child_abs, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (pkg_entries_add(list, child_rel, 1) != 0) {
                    snprintf(error, error_size, "out of memory");
                    status = -1;
                } else {
                    status = package_collect_walk(root_abs, child_rel,
                                                  exclude_abs, list, error,
                                                  error_size);
                }
            } else if (S_ISREG(st.st_mode)) {
                if (pkg_entries_add(list, child_rel, 0) != 0) {
                    snprintf(error, error_size, "out of memory");
                    status = -1;
                }
            }
        }
        free(child_rel);
        free(child_abs);
    }
    dirlist_free(&names);
    free(dir_abs);
    return status;
}

static int tar_set_octal(char *field, size_t width, unsigned long long value) {
    char buf[64];
    int written = snprintf(buf, sizeof(buf), "%0*llo", (int)(width - 1),
                           value);
    if (written < 0 || (size_t)written >= width) return -1;
    memset(field, '0', width - 1);
    memcpy(field, buf, width - 1);
    field[width - 1] = '\0';
    return 0;
}

static int tar_write_header(FILE *out, const char *name, int is_dir,
                            unsigned mode, unsigned long long size,
                            char *error, size_t error_size) {
    unsigned char header[512];
    memset(header, 0, sizeof(header));
    size_t nlen = strlen(name);
    if (nlen <= 100) {
        memcpy(header, name, nlen);
    } else {
        int found = 0;
        for (size_t split = nlen; split > 0; split--) {
            if (name[split - 1] != '/') continue;
            size_t prefix_len = split - 1;
            size_t suffix_len = nlen - split;
            if (prefix_len <= 155 && suffix_len <= 100 && prefix_len > 0 &&
                suffix_len > 0) {
                memcpy(header + 345, name, prefix_len);
                memcpy(header, name + split, suffix_len);
                found = 1;
                break;
            }
        }
        if (!found) {
            snprintf(error, error_size,
                     "path '%s' is too long for a tar archive", name);
            return -1;
        }
    }
    if (tar_set_octal((char *)header + 100, 8, mode) != 0 ||
        tar_set_octal((char *)header + 108, 8, 0) != 0 ||
        tar_set_octal((char *)header + 116, 8, 0) != 0 ||
        tar_set_octal((char *)header + 124, 12, size) != 0 ||
        tar_set_octal((char *)header + 136, 12, 0) != 0) {
        snprintf(error, error_size, "file too large for tar archive");
        return -1;
    }
    header[156] = is_dir ? '5' : '0';
    memcpy(header + 257, "ustar", 5);
    header[257 + 5] = '\0';
    memcpy(header + 263, "00", 2);
    memset(header + 148, ' ', 8);
    unsigned sum = 0;
    for (size_t i = 0; i < sizeof(header); i++) sum += header[i];
    char chksum[9];
    snprintf(chksum, sizeof(chksum), "%06o", sum);
    memcpy(header + 148, chksum, 6);
    header[154] = '\0';
    header[155] = ' ';
    if (fwrite(header, 1, sizeof(header), out) != sizeof(header)) {
        snprintf(error, error_size, "cannot write archive: %s",
                 strerror(errno));
        return -1;
    }
    return 0;
}

static int package_write_tar(const char *root_abs, const PkgEntryList *entries,
                             const char *output_path, const char *prefix, char *error,
                             size_t error_size) {
    FILE *out = fopen(output_path, "wb");
    if (!out) {
        snprintf(error, error_size, "cannot create '%s': %s", output_path,
                 strerror(errno));
        return -1;
    }
    int status = 0;
    for (size_t i = 0; i < entries->count && status == 0; i++) {
        const PkgEntry *entry = &entries->items[i];
        char *abs = join_path(root_abs, entry->rel);
        if (!abs) {
            snprintf(error, error_size, "out of memory");
            status = -1;
            break;
        }
        struct stat st;
        if (stat(abs, &st) != 0) {
            snprintf(error, error_size, "cannot stat '%s': %s", abs,
                     strerror(errno));
            free(abs);
            status = -1;
            break;
        }
        char *name = NULL;
        if (entry->is_dir) {
            size_t len = strlen(entry->rel);
            name = (char *)malloc(len + 2);
            if (!name) {
                snprintf(error, error_size, "out of memory");
                free(abs);
                status = -1;
                break;
            }
            memcpy(name, entry->rel, len);
            name[len] = '/';
            name[len + 1] = '\0';
        } else {
            name = dup_text(entry->rel, strlen(entry->rel));
            if (!name) {
                snprintf(error, error_size, "out of memory");
                free(abs);
                status = -1;
                break;
            }
        }
        unsigned mode = (unsigned)(st.st_mode & 0777);
        if (prefix) {
            char *prefixed = join_path(prefix, name);
            free(name);
            if (!prefixed) {
                free(abs);
                snprintf(error, error_size, "out of memory");
                status = -1;
                break;
            }
            name = prefixed;
            mode = (mode & 0111) ? 0755 : 0644;
        }
        if (tar_write_header(out, name, entry->is_dir, mode,
                             entry->is_dir ? 0 : (unsigned long long)st.st_size,
                             error, error_size) != 0) {
            free(name);
            free(abs);
            status = -1;
            break;
        }
        free(name);
        if (!entry->is_dir) {
            FILE *in = fopen(abs, "rb");
            if (!in) {
                snprintf(error, error_size, "cannot read '%s': %s", abs,
                         strerror(errno));
                free(abs);
                status = -1;
                break;
            }
            unsigned char buffer[8192];
            size_t got;
            unsigned long long written = 0;
            while ((got = fread(buffer, 1, sizeof(buffer), in)) > 0) {
                if (fwrite(buffer, 1, got, out) != got) {
                    snprintf(error, error_size, "cannot write archive: %s",
                             strerror(errno));
                    status = -1;
                    break;
                }
                written += got;
            }
            if (status == 0 && ferror(in)) {
                snprintf(error, error_size, "cannot read '%s': %s", abs,
                         strerror(errno));
                status = -1;
            }
            fclose(in);
            if (status == 0 && written != (unsigned long long)st.st_size) {
                snprintf(error, error_size, "file changed while archiving '%s'", abs);
                status = -1;
            }
            if (status == 0 && written % 512 != 0) {
                size_t pad = (size_t)(512 - (written % 512));
                unsigned char zeros[512];
                memset(zeros, 0, sizeof(zeros));
                if (fwrite(zeros, 1, pad, out) != pad) {
                    snprintf(error, error_size, "cannot write archive: %s",
                             strerror(errno));
                    status = -1;
                }
            }
        }
        free(abs);
    }
    if (status == 0) {
        unsigned char zeros[1024];
        memset(zeros, 0, sizeof(zeros));
        if (fwrite(zeros, 1, sizeof(zeros), out) != sizeof(zeros)) {
            snprintf(error, error_size, "cannot finish archive: %s",
                     strerror(errno));
            status = -1;
        }
    }
    if (fclose(out) != 0 && status == 0) {
        snprintf(error, error_size, "cannot close archive: %s",
                 strerror(errno));
        status = -1;
    }
    if (status != 0) unlink(output_path);
    return status;
}

static int ensure_parent_directory(const char *path, char *error,
                                   size_t error_size) {
    char *copy = dup_text(path, strlen(path));
    if (!copy) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    char *slash = strrchr(copy, '/');
    if (!slash || slash == copy) {
        free(copy);
        return 0;
    }
    *slash = '\0';
    int status = cfpkg_mkdir_p(copy, error, error_size);
    free(copy);
    return status;
}

static int ends_with(const char *text, const char *suffix) {
    size_t n = strlen(text), len = strlen(suffix);
    return n >= len && !strcmp(text + n - len, suffix);
}

/* Release archives use one versioned directory. Git supplies the file list
 * in a checkout, but the bytes come from the working tree. */
static int dist_collect(const char *root, const char *output, PkgEntryList *files,
                        char *error, size_t size) {
    char *git = join_path(root, ".git");
    int tracked = git && cfpkg_path_exists(git);
    free(git);
    if (!tracked) {
        PkgEntryList tree = {0};
        int rc = package_collect_walk(root, "", output, &tree, error, size);
        for (size_t i = 0; !rc && i < tree.count; i++) {
            const char *path = tree.items[i].rel;
            const char *side = !strncmp(output, root, strlen(root)) ? output + strlen(root) : "";
            if (*side == '/' &&
                !strncmp(path, side + 1, strlen(side + 1)) &&
                !strcmp(path + strlen(side + 1), ".sha256")) continue;
            if (tree.items[i].is_dir || !strncmp(path, "build/", 6) ||
                !strncmp(path, "dist/", 5) || !strncmp(path, ".env", 4) ||
                !strcmp(path, "compile_commands.json") || !strcmp(path, ".DS_Store") ||
                strstr(path, "/.git/") || strstr(path, "/target/") ||
                strstr(path, "__pycache__/")) continue;
            if (pkg_entries_add(files, path, 0)) {
                snprintf(error, size, "out of memory");
                rc = -1;
            }
        }
        pkg_entries_free(&tree);
        return rc;
    }
    char *args[] = {"git", "-C", (char *)root, "ls-files", "-z", "--cached", "--", ".", NULL};
    char *paths = NULL;
    size_t length;
    if (cfpkg_run_capture(args, &paths, &length)) {
        free(paths);
        snprintf(error, size, "cannot enumerate tracked source files");
        return -1;
    }
    for (size_t pos = 0; pos < length;) {
        char *path = paths + pos;
        pos += strlen(path) + 1;
        char *abs = join_path(root, path);
        struct stat st;
        if (!abs || pos > length || lstat(abs, &st) || !S_ISREG(st.st_mode)) {
            snprintf(error, size, "missing or unsupported tracked file '%s'", path);
            free(abs);
            free(paths);
            return -1;
        }
        if (!strcmp(abs, output) || pkg_entries_add(files, path, 0)) {
            snprintf(error, size, "cannot package tracked path '%s'", path);
            free(abs);
            free(paths);
            return -1;
        }
        free(abs);
    }
    free(paths);
    return 0;
}

static int dist_gzip(const char *input, int fd) {
#ifdef _WIN32
    {
        int saved = _dup(STDOUT_FILENO);
        if (saved < 0) return -1;
        if (_dup2(fd, STDOUT_FILENO) < 0) {
            _close(saved);
            return -1;
        }
        char *args[] = {"gzip", "-n", "-c", (char *)input, NULL};
        intptr_t rc = _spawnvp(P_WAIT, "gzip", args);
        _dup2(saved, STDOUT_FILENO);
        _close(saved);
        return rc == 0 ? 0 : -1;
    }
#else
    pid_t pid = fork();
    if (!pid) {
        if (dup2(fd, STDOUT_FILENO) < 0) _exit(1);
        execlp("gzip", "gzip", "-n", "-c", input, (char *)NULL);
        _exit(127);
    }
    close(fd);
    if (pid < 0) return -1;
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
#endif /* !_WIN32 */
}

static int dist_write(const char *root, PkgEntryList *files, const char *prefix,
                      const char *output, int gzip, char *error, size_t size) {
    if (ensure_parent_directory(output, error, size)) return -1;
    char *tar = fmt("%s.tar.XXXXXX", output), *tmp = fmt("%s.tmp.XXXXXX", output);
    char *sidecar = fmt("%s.sha256", output), *sum = fmt("%s.XXXXXX", sidecar);
    char *archive = gzip ? tmp : tar;
    int rc = -1;
    int fd = mkstemp(tar);
    if (fd < 0) goto failed;
    close(fd);
    if (package_write_tar(root, files, tar, prefix, error, size)) goto done;
    if (gzip) {
        fd = mkstemp(tmp);
        if (fd < 0) goto failed;
        if (dist_gzip(tar, fd)) {
            snprintf(error, size, "gzip failed while compressing %s", output);
            goto done;
        }
    }
    char digest[65];
    if (hash_file_hex(archive, digest, error, size)) goto done;
    fd = mkstemp(sum);
    if (fd < 0) goto failed;
    int n = dprintf(fd, "%s  %s\n", digest, base_name(output));
    if (close(fd) || n < 0 || chmod(archive, 0644) || chmod(sum, 0644) ||
        rename(archive, output) || rename(sum, sidecar)) goto failed;
    rc = 0;
    goto done;
failed:
    snprintf(error, size, "cannot publish '%s': %s", output, strerror(errno));
done:
    unlink(tar);
    unlink(tmp);
    unlink(sum);
    free(tar);
    free(tmp);
    free(sum);
    free(sidecar);
    return rc;
}

/* Only extract the archive we just created. Build from the extracted
 * directory so that missing files cannot be supplied by the source tree. */
static int dist_check(const char *argv0, const char *archive, const char *prefix,
                      int native, int test, char *jobs) {
    char tmp[] = "/tmp/cfpkg-distcheck-XXXXXX";
    if (!mkdtemp(tmp)) {
        errorf("cannot create distcheck directory: %s", strerror(errno));
        return 1;
    }
    char *program = strchr(argv0, '/') ? normalize_abs_path(argv0) : dup_text(argv0, strlen(argv0));
    char *source = join_path(tmp, prefix), *stage = join_path(tmp, "stage");
    char *extract[] = {"tar", "-xf", (char *)archive, "-C", tmp, NULL};
    int status = 1;
    if (!program || !source || !stage || cfpkg_run_process(extract) != 0) {
        errorf("cannot extract release '%s'", archive);
        goto done;
    }
    fflush(NULL);
#ifdef _WIN32
    {
        char saved_cwd[CFPKG_PATH_MAX];
        int have_saved = _getcwd(saved_cwd, (int)sizeof(saved_cwd)) != NULL;
        char *build[] = {program, "build", jobs, NULL};
        char *tests[] = {program, "test", jobs, NULL};
        char *install[] = {program, "install", "--prefix", "/usr", "--destdir", stage, jobs, NULL};
        char *uninstall[] = {program, "uninstall", "--prefix", "/usr", "--destdir", stage, NULL};
        char *clean[] = {program, "clean", NULL};
        if (chdir(source) == 0 && !cfpkg_run_process(build) &&
            (!test || !cfpkg_run_process(tests)) &&
            (!native || (!cfpkg_run_process(install) && !cfpkg_run_process(uninstall))) &&
            !cfpkg_run_process(clean))
            status = 0;
        if (have_saved) _chdir(saved_cwd);
    }
#else
    pid_t pid = fork();
    if (!pid) {
        if (chdir(source)) _exit(1);
        char *build[] = {program, "build", jobs, NULL};
        char *tests[] = {program, "test", jobs, NULL};
        char *install[] = {program, "install", "--prefix", "/usr", "--destdir", stage, jobs, NULL};
        char *uninstall[] = {program, "uninstall", "--prefix", "/usr", "--destdir", stage, NULL};
        char *clean[] = {program, "clean", NULL};
        if (cfpkg_run_process(build) ||
            (test && cfpkg_run_process(tests)) ||
            (native && (cfpkg_run_process(install) || cfpkg_run_process(uninstall))) ||
            cfpkg_run_process(clean)) _exit(1);
        _exit(0);
    }
    if (pid > 0) {
        int result;
        pid_t waited;
        do waited = waitpid(pid, &result, 0); while (waited < 0 && errno == EINTR);
        if (waited == pid && WIFEXITED(result)) status = WEXITSTATUS(result);
    }
#endif /* !_WIN32 */
done:
    free(program);
    free(source);
    free(stage);
    char error[512];
    if (cfpkg_remove_tree(tmp, error, sizeof(error))) {
        errorf("%s", error);
        status = 1;
    }
    if (status) errorf("distcheck failed for %s", prefix);
    else printf("Verified %s\n", prefix);
    return status;
}

int cfpkg_cmd_dist(int argc, char **argv) {
    int check = !strcmp(argv[1], "distcheck");
    int list = 0, test = 0;
    char *jobs = NULL;
    const char *dest = NULL;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
            if (check) puts("Usage: cfpkg distcheck [--test] [-jN] [--output FILE.tar.gz|FILE.tar]\n"
                            "Build a fresh source release in a temporary directory.");
            else puts("Usage: cfpkg dist [--list] [--output FILE.tar.gz|FILE.tar]\n"
                 "Create a versioned source release and SHA-256 checksum in target/dist.");
            return 0;
        }
        if (!check && !strcmp(arg, "--list")) list = 1;
        else if (check && !strcmp(arg, "--test")) test = 1;
        else if (check && !strncmp(arg, "-j", 2)) {
            const char *n = arg + 2;
            if (!*n && i + 1 < argc && argv[i + 1][0] != '-') n = argv[++i];
            if (strspn(n, "0123456789") != strlen(n)) {
                errorf("expected -j or -jN");
                return 2;
            }
            jobs = fmt("-j%s", n);
        }
        else if ((!strcmp(arg, "--output") || !strcmp(arg, "-o")) && i + 1 < argc)
            dest = argv[++i];
        else if (!strncmp(arg, "--output=", 9)) dest = arg + 9;
        else {
            errorf("unknown or incomplete dist option '%s'", arg);
            return 2;
        }
    }
    char error[512] = {0};
    char *root = cfpkg_find_package_root(error, sizeof(error));
    CfPkgManifest *m = NULL;
    if (!root || load_manifest_at(root, &m, error, sizeof(error))) {
        errorf("%s", error);
        free(root);
        return 1;
    }
    if (!m->has_package) {
        errorf("dist needs a package name and version");
        cfpkg_manifest_free(m);
        free(root);
        return 1;
    }
    if (jobs && !m->use_cc) {
        errorf("-j requires a native cc build");
        cfpkg_manifest_free(m);
        free(root);
        free(jobs);
        return 2;
    }
    char *prefix = fmt("%s-%s", m->name, m->version);
    char *output = dest ? normalize_abs_path(dest) : fmt("%s/target/dist/%s.tar.gz", root, prefix);
    PkgEntryList files = {0};
    int rc = 1;
    if (!output || (!ends_with(output, ".tar") && !ends_with(output, ".tar.gz"))) {
        errorf("dist output must end in .tar or .tar.gz");
        rc = 2;
        goto done;
    }
    if (dist_collect(root, output, &files, error, sizeof(error))) {
        errorf("%s", error);
        goto done;
    }
    const char *name = cfpkg_manifest_name(root);
    int manifest = 0;
    for (size_t i = 0; i < files.count; i++)
        if (!strcmp(files.items[i].rel, name)) manifest = 1;
    if (!manifest) {
        errorf("%s is absent from the distribution file list", name);
        goto done;
    }
    if (list) {
        for (size_t i = 0; i < files.count; i++)
            printf("%s/%s\n", prefix, files.items[i].rel);
    } else {
        if (dist_write(root, &files, prefix, output, ends_with(output, ".tar.gz"),
                       error, sizeof(error))) {
            errorf("%s", error);
            goto done;
        }
        printf("Created %s and %s.sha256\n", output, output);
    }
    rc = check ? dist_check(argv[0], output, prefix, m->use_cc, test, jobs) : 0;
done:
    free(jobs);
    pkg_entries_free(&files);
    free(output);
    free(prefix);
    cfpkg_manifest_free(m);
    free(root);
    return rc;
}

typedef struct {
    char *key;
    char *old_path;
    char *new_path;
} PkgDepRewrite;

typedef struct {
    PkgDepRewrite *items;
    size_t count;
    size_t cap;
} PkgRewriteList;

typedef struct {
    char *src_abs;
    char *archive_rel;
    char *manifest_name;
    CfPkgManifest *manifest;
    int owns_manifest;
    int files_copied;
} PkgUnit;

typedef struct {
    PkgUnit *items;
    size_t count;
    size_t cap;
} PkgUnitList;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} PkgBuf;

static void pkg_rewrites_free(PkgRewriteList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].key);
        free(list->items[i].old_path);
        free(list->items[i].new_path);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int pkg_rewrites_add(PkgRewriteList *list, const char *key,
                            const char *old_path, const char *new_path) {
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        PkgDepRewrite *grown = (PkgDepRewrite *)realloc(
            list->items, cap * sizeof(*grown));
        if (!grown) return -1;
        list->items = grown;
        list->cap = cap;
    }
    PkgDepRewrite *r = &list->items[list->count];
    r->key = dup_text(key, strlen(key));
    r->old_path = dup_text(old_path, strlen(old_path));
    r->new_path = dup_text(new_path, strlen(new_path));
    if (!r->key || !r->old_path || !r->new_path) {
        free(r->key);
        free(r->old_path);
        free(r->new_path);
        return -1;
    }
    list->count++;
    return 0;
}

static void pkg_units_free(PkgUnitList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].src_abs);
        free(list->items[i].archive_rel);
        free(list->items[i].manifest_name);
        if (list->items[i].owns_manifest)
            cfpkg_manifest_free(list->items[i].manifest);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static PkgUnit *pkg_unit_find(PkgUnitList *list, const char *src_abs) {
    for (size_t i = 0; i < list->count; i++)
        if (!strcmp(list->items[i].src_abs, src_abs))
            return &list->items[i];
    return NULL;
}

static PkgUnit *pkg_unit_find_release(PkgUnitList *list, const char *key) {
    for (size_t i = 0; i < list->count; i++)
        if (!strcmp(list->items[i].archive_rel, key))
            return &list->items[i];
    return NULL;
}

static int pkg_unit_add(PkgUnitList *list, const char *src_abs,
                        const char *archive_rel, CfPkgManifest *manifest,
                        int owns_manifest, const char *manifest_name,
                        int files_copied, char *error, size_t error_size) {
    PkgUnit *existing = pkg_unit_find(list, src_abs);
    if (existing) return 0;
    for (size_t i = 0; i < list->count; i++) {
        if (!strcmp(list->items[i].archive_rel, archive_rel)) {
            snprintf(error, error_size,
                     "duplicate package name '%s' at %s and %s",
                     manifest->name, list->items[i].src_abs, src_abs);
            return -1;
        }
    }
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        PkgUnit *grown = (PkgUnit *)realloc(list->items,
                                            cap * sizeof(*grown));
        if (!grown) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        list->items = grown;
        list->cap = cap;
    }
    PkgUnit *u = &list->items[list->count];
    memset(u, 0, sizeof(*u));
    u->src_abs = dup_text(src_abs, strlen(src_abs));
    u->archive_rel = dup_text(archive_rel, strlen(archive_rel));
    u->manifest_name = dup_text(manifest_name, strlen(manifest_name));
    u->manifest = manifest;
    u->owns_manifest = owns_manifest;
    u->files_copied = files_copied;
    if (!u->src_abs || !u->archive_rel || !u->manifest_name) {
        free(u->src_abs); free(u->archive_rel); free(u->manifest_name);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    list->count++;
    return 0;
}

static int pkg_buf_add(PkgBuf *b, const char *data, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 256;
        while (cap < b->len + n + 1) cap *= 2;
        char *grown = (char *)realloc(b->data, cap);
        if (!grown) return -1;
        b->data = grown;
        b->cap = cap;
    }
    if (n) memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

static const char *pkg_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static int pkg_match_key(const char *key, size_t len, const char *wanted) {
    while (len && (key[0] == ' ' || key[0] == '\t')) { key++; len--; }
    while (len && (key[len - 1] == ' ' || key[len - 1] == '\t')) len--;
    if (len >= 2 && ((key[0] == '"' && key[len - 1] == '"') ||
                     (key[0] == '\'' && key[len - 1] == '\''))) {
        key++;
        len -= 2;
    }
    return strlen(wanted) == len && !memcmp(key, wanted, len);
}

static int pkg_replace_quoted(const char *line, size_t len,
                              const char *old_path, const char *new_path,
                              PkgBuf *out, int *replaced) {
    char old_dq[CFPKG_PATH_MAX], old_sq[CFPKG_PATH_MAX];
    char new_dq[CFPKG_PATH_MAX], new_sq[CFPKG_PATH_MAX];
    if (snprintf(old_dq, sizeof(old_dq), "\"%s\"", old_path) >= (int)sizeof(old_dq) ||
        snprintf(old_sq, sizeof(old_sq), "'%s'", old_path) >= (int)sizeof(old_sq) ||
        snprintf(new_dq, sizeof(new_dq), "\"%s\"", new_path) >= (int)sizeof(new_dq) ||
        snprintf(new_sq, sizeof(new_sq), "'%s'", new_path) >= (int)sizeof(new_sq))
        return -1;
    const char *line_end = line + len;
    for (const char *p = line; p < line_end; p++) {
        if (*p != '"' && *p != '\'') continue;
        const char *old = *p == '"' ? old_dq : old_sq;
        const char *nw = *p == '"' ? new_dq : new_sq;
        size_t olen = strlen(old), nlen = strlen(nw);
        if ((size_t)(line_end - p) >= olen && !memcmp(p, old, olen)) {
            if (pkg_buf_add(out, line, (size_t)(p - line)) != 0 ||
                pkg_buf_add(out, nw, nlen) != 0 ||
                pkg_buf_add(out, p + olen, (size_t)(line_end - (p + olen))) != 0)
                return -1;
            *replaced = 1;
            return 0;
        }
    }
    return 0;
}

static int pkg_rewrite_manifest_text(const char *source,
                                     const PkgRewriteList *rewrites,
                                     char **out_text, char *error,
                                     size_t error_size) {
    *out_text = NULL;
    if (!rewrites->count) {
        *out_text = dup_text(source, strlen(source));
        if (!*out_text) snprintf(error, error_size, "out of memory");
        return *out_text ? 0 : -1;
    }
    PkgBuf out;
    memset(&out, 0, sizeof(out));
    int mode = 0; /* 0 other, 1 dependency table entry, 2 dependency subtable */
    char subkey[256] = {0};
    const char *cursor = source;
    while (*cursor) {
        const char *nl = strchr(cursor, '\n');
        size_t len = nl ? (size_t)(nl - cursor) : strlen(cursor);
        const char *line = cursor;
        cursor += len + (nl ? 1 : 0);
        const char *trim = pkg_skip_ws(line);
        size_t trim_len = len - (size_t)(trim - line);
        const char *nl_part = nl ? "\n" : "";
        if (trim_len && *trim == '[' && trim_len >= 2 &&
            !(trim_len >= 4 && trim[1] == '[')) {
            const char *close = memchr(trim + 1, ']', trim_len - 1);
            if (close) {
                const char *name = trim + 1;
                size_t nlen = (size_t)(close - name);
                while (nlen && (*name == ' ' || *name == '\t')) { name++; nlen--; }
                while (nlen && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t'))
                    nlen--;
                mode = 0;
                subkey[0] = '\0';
                if (nlen == 12 && !memcmp(name, "dependencies", 12)) {
                    mode = 1;
                } else if (nlen == 16 && !memcmp(name, "dev-dependencies", 16)) {
                    mode = 1;
                } else if (nlen > 13 && !memcmp(name, "dependencies.", 13)) {
                    mode = 2;
                    size_t klen = nlen - 13;
                    if (klen >= sizeof(subkey)) klen = sizeof(subkey) - 1;
                    memcpy(subkey, name + 13, klen);
                    subkey[klen] = '\0';
                    if (klen >= 2 && ((subkey[0] == '"' && subkey[klen - 1] == '"') ||
                                      (subkey[0] == '\'' && subkey[klen - 1] == '\''))) {
                        memmove(subkey, subkey + 1, klen - 2);
                        subkey[klen - 2] = '\0';
                    }
                } else if (nlen > 17 && !memcmp(name, "dev-dependencies.", 17)) {
                    mode = 2;
                    size_t klen = nlen - 17;
                    if (klen >= sizeof(subkey)) klen = sizeof(subkey) - 1;
                    memcpy(subkey, name + 17, klen);
                    subkey[klen] = '\0';
                    if (klen >= 2 && ((subkey[0] == '"' && subkey[klen - 1] == '"') ||
                                      (subkey[0] == '\'' && subkey[klen - 1] == '\''))) {
                        memmove(subkey, subkey + 1, klen - 2);
                        subkey[klen - 2] = '\0';
                    }
                }
            }
        } else if (mode == 1 || mode == 2) {
            const char *eq = memchr(trim, '=', trim_len);
            if (eq) {
                const char *key = trim;
                size_t klen = (size_t)(eq - trim);
                const char *match_key = key;
                size_t match_len = klen;
                int path_line = 0;
                if (mode == 2) {
                    path_line = pkg_match_key(key, klen, "path");
                    match_key = subkey;
                    match_len = strlen(subkey);
                }
                if ((mode == 1 || path_line) && match_len) {
                    for (size_t i = 0; i < rewrites->count; i++) {
                        const PkgDepRewrite *r = &rewrites->items[i];
                        int key_match = mode == 2 ?
                            !strcmp(subkey, r->key) :
                            pkg_match_key(match_key, match_len, r->key);
                        if (!key_match) continue;
                        int replaced = 0;
                        PkgBuf replaced_line;
                        memset(&replaced_line, 0, sizeof(replaced_line));
                        if (pkg_replace_quoted(line, len, r->old_path,
                                               r->new_path, &replaced_line,
                                               &replaced) != 0) {
                            free(replaced_line.data);
                            free(out.data);
                            snprintf(error, error_size, "out of memory");
                            return -1;
                        }
                        if (replaced) {
                            if (pkg_buf_add(&out, replaced_line.data,
                                            replaced_line.len) != 0 ||
                                pkg_buf_add(&out, nl_part, strlen(nl_part)) != 0) {
                                free(replaced_line.data);
                                free(out.data);
                                snprintf(error, error_size, "out of memory");
                                return -1;
                            }
                            free(replaced_line.data);
                            line = NULL;
                            break;
                        }
                        free(replaced_line.data);
                    }
                }
            }
        }
        if (line && (pkg_buf_add(&out, line, len) != 0 ||
                     pkg_buf_add(&out, nl_part, strlen(nl_part)) != 0)) {
            free(out.data);
            snprintf(error, error_size, "out of memory");
            return -1;
        }
    }
    if (!out.data) {
        out.data = dup_text("", 0);
        if (!out.data) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
    }
    *out_text = out.data;
    return 0;
}

static int pkg_copy_file(const char *src, const char *dst, mode_t mode,
                         char *error, size_t error_size) {
    FILE *in = fopen(src, "rb");
    if (!in) {
        snprintf(error, error_size, "cannot read '%s': %s", src,
                 strerror(errno));
        return -1;
    }
    FILE *out = fopen(dst, "wb");
    if (!out) {
        snprintf(error, error_size, "cannot write '%s': %s", dst,
                 strerror(errno));
        fclose(in);
        return -1;
    }
    unsigned char buffer[8192];
    size_t got;
    int status = 0;
    while ((got = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (fwrite(buffer, 1, got, out) != got) {
            snprintf(error, error_size, "cannot write '%s': %s", dst,
                     strerror(errno));
            status = -1;
            break;
        }
    }
    if (status == 0 && ferror(in)) {
        snprintf(error, error_size, "cannot read '%s': %s", src,
                 strerror(errno));
        status = -1;
    }
    if (fclose(in) != 0 && status == 0) status = -1;
    if (fclose(out) != 0 && status == 0) status = -1;
    if (status != 0) {
        unlink(dst);
        return -1;
    }
    chmod(dst, mode & 0777);
    return 0;
}

static int pkg_copy_tree_walk(const char *src_abs, const char *dst_abs,
                              const char *exclude_abs, char *error,
                              size_t error_size) {
    DIR *dir = opendir(src_abs);
    if (!dir) {
        snprintf(error, error_size, "cannot open directory '%s': %s", src_abs,
                 strerror(errno));
        return -1;
    }
    DirList names;
    memset(&names, 0, sizeof(names));
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (!strcmp(entry->d_name, ".git") || !strcmp(entry->d_name, "target") ||
            !strcmp(entry->d_name, "cfpkg.lock"))
            continue;
        if (dirlist_add(&names, entry->d_name) != 0) {
            snprintf(error, error_size, "out of memory");
            dirlist_free(&names);
            closedir(dir);
            return -1;
        }
    }
    closedir(dir);
    dirlist_sort(&names);
    int status = 0;
    for (size_t i = 0; i < names.count && status == 0; i++) {
        char *src = join_path(src_abs, names.items[i]);
        char *dst = join_path(dst_abs, names.items[i]);
        if (!src || !dst) {
            snprintf(error, error_size, "out of memory");
            free(src); free(dst);
            status = -1;
            break;
        }
        struct stat st;
        if (lstat(src, &st) != 0) {
            snprintf(error, error_size, "cannot stat '%s': %s", src,
                     strerror(errno));
            status = -1;
        } else if (exclude_abs && !strcmp(src, exclude_abs)) {
            /* skip output archive */
        } else if (S_ISDIR(st.st_mode)) {
            if (cfpkg_mkdir_p(dst, error, error_size) != 0)
                status = -1;
            else
                status = pkg_copy_tree_walk(src, dst, exclude_abs, error,
                                            error_size);
        } else if (S_ISREG(st.st_mode)) {
            status = pkg_copy_file(src, dst, st.st_mode, error, error_size);
        }
        free(src);
        free(dst);
    }
    dirlist_free(&names);
    return status;
}

static int pkg_copy_tree(const char *src_abs, const char *dst_abs,
                         const char *exclude_abs, char *error,
                         size_t error_size) {
    if (cfpkg_mkdir_p(dst_abs, error, error_size) != 0) return -1;
    return pkg_copy_tree_walk(src_abs, dst_abs, exclude_abs, error, error_size);
}

static int pkg_path_is_under(const char *root_abs, const char *path_abs) {
    size_t rlen = strlen(root_abs);
    while (rlen > 1 && root_abs[rlen - 1] == '/') rlen--;
    return !strncmp(root_abs, path_abs, rlen) &&
           (path_abs[rlen] == '\0' || path_abs[rlen] == '/');
}

static char *pkg_archive_relative(const char *from_rel, const char *to_rel) {
    char from_buf[CFPKG_PATH_MAX], to_buf[CFPKG_PATH_MAX];
    snprintf(from_buf, sizeof(from_buf), "/%s", from_rel);
    snprintf(to_buf, sizeof(to_buf), "/%s", to_rel);
    char *rel = path_relative_to(from_buf, to_buf);
    if (rel && !strcmp(rel, ".")) {
        free(rel);
        rel = dup_text("", 0);
    }
    return rel;
}

static char *pkg_manifest_base(const char *dir_abs) {
    char *path = package_manifest_path(dir_abs);
    if (!path) return NULL;
    const char *base = base_name(path);
    char *out = dup_text(base, strlen(base));
    free(path);
    return out;
}

static int pkg_load_manifest_unit(const char *dir_abs, CfPkgManifest **out,
                                  char *error, size_t error_size) {
    char *manifest = package_manifest_path(dir_abs);
    if (!manifest) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int exists = cfpkg_is_regular_file(manifest);
    free(manifest);
    if (!exists) {
        snprintf(error, error_size, "dependency at '%s' has no manifest", dir_abs);
        return -1;
    }
    if (load_manifest_at(dir_abs, out, error, error_size) != 0) return -1;
    if (!(*out)->has_package) {
        cfpkg_manifest_free(*out);
        *out = NULL;
        snprintf(error, error_size,
                 "dependency at '%s' is not a package", dir_abs);
        return -1;
    }
    return 0;
}

static int pkg_collect_rewrites(PkgUnitList *units, PkgUnit *unit,
                                PkgRewriteList *rewrites, char *error,
                                size_t error_size) {
    struct {
        CfPkgDependency *deps;
        size_t count;
    } groups[2] = {
        {unit->manifest->dependencies, unit->manifest->dependency_count},
        {unit->manifest->dev_dependencies, unit->manifest->dev_dependency_count},
    };
    for (int g = 0; g < 2; g++) {
        for (size_t i = 0; i < groups[g].count; i++) {
            CfPkgDependency *dep = &groups[g].deps[i];
            if (dep->source != CFPKG_DEP_PATH || !dep->path) continue;
            char *abs = resolve_relative_path(unit->src_abs, dep->path);
            if (!abs) {
                snprintf(error, error_size, "out of memory");
                return -1;
            }
            PkgUnit *target = pkg_unit_find(units, abs);
            if (!target) {
                snprintf(error, error_size,
                         "internal error: unresolved package dependency '%s'",
                         dep->name);
                free(abs);
                return -1;
            }
            char *new_rel = pkg_archive_relative(unit->archive_rel,
                                                 target->archive_rel);
            if (!new_rel) {
                snprintf(error, error_size, "out of memory");
                free(abs);
                return -1;
            }
            if (pkg_rewrites_add(rewrites, dep->name, dep->path, new_rel) != 0) {
                snprintf(error, error_size, "out of memory");
                free(abs);
                free(new_rel);
                return -1;
            }
            free(abs);
            free(new_rel);
        }
    }
    return 0;
}

static int pkg_write_rewritten_manifest(const char *stage_abs, PkgUnit *unit,
                                        const PkgRewriteList *rewrites,
                                        char *error, size_t error_size) {
    char *manifest_path = package_manifest_path(unit->src_abs);
    char *source = NULL;
    size_t source_len = 0;
    if (!manifest_path) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    char read_error[256];
    if (cfpkg_read_file(manifest_path, &source, &source_len, read_error,
                        sizeof(read_error)) != 0) {
        snprintf(error, error_size, "%s", read_error);
        free(manifest_path);
        return -1;
    }
    free(manifest_path);
    if (!rewrites->count) {
        free(source);
        return 0;
    }
    char *rewritten = NULL;
    if (pkg_rewrite_manifest_text(source, rewrites, &rewritten, error,
                                  error_size) != 0) {
        free(source);
        return -1;
    }
    free(source);
    CfPkgManifest *check = NULL;
    CfPkgManifestError merr;
    if (cfpkg_manifest_parse(rewritten, strlen(rewritten), &check, &merr) != 0) {
        snprintf(error, error_size,
                 "rewritten manifest for '%s' is invalid: %s",
                 unit->manifest->name, merr.message);
        free(rewritten);
        return -1;
    }
    for (size_t i = 0; i < rewrites->count; i++) {
        const PkgDepRewrite *r = &rewrites->items[i];
        const CfPkgDependency *found = NULL;
        for (size_t j = 0; j < check->dependency_count && !found; j++)
            if (!strcmp(check->dependencies[j].name, r->key))
                found = &check->dependencies[j];
        for (size_t j = 0; j < check->dev_dependency_count && !found; j++)
            if (!strcmp(check->dev_dependencies[j].name, r->key))
                found = &check->dev_dependencies[j];
        if (!found || found->source != CFPKG_DEP_PATH || !found->path ||
            strcmp(found->path, r->new_path) != 0) {
            snprintf(error, error_size,
                     "could not rewrite path dependency '%s' in '%s'",
                     r->key, unit->src_abs);
            cfpkg_manifest_free(check);
            free(rewritten);
            return -1;
        }
    }
    cfpkg_manifest_free(check);
    char *dir = unit->archive_rel[0] ? join_path(stage_abs, unit->archive_rel)
                                     : dup_text(stage_abs, strlen(stage_abs));
    if (!dir) {
        free(rewritten);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    char *dest = join_path(dir, unit->manifest_name);
    free(dir);
    if (!dest) {
        free(rewritten);
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    int rc = cfpkg_write_file(dest, rewritten, strlen(rewritten), error,
                              error_size);
    free(dest);
    free(rewritten);
    return rc;
}

static int pkg_units_discover(PkgUnitList *units, const char *root_abs,
                              const char *stage_abs, char *error,
                              size_t error_size) {
    for (size_t ui = 0; ui < units->count; ui++) {
        PkgUnit *unit = &units->items[ui];
        char *unit_src = dup_text(unit->src_abs, strlen(unit->src_abs));
        struct {
            CfPkgDependency *deps;
            size_t count;
        } groups[2] = {
            {unit->manifest->dependencies, unit->manifest->dependency_count},
            {unit->manifest->dev_dependencies, unit->manifest->dev_dependency_count},
        };
        if (!unit_src) {
            snprintf(error, error_size, "out of memory");
            return -1;
        }
        int failed = 0;
        for (int g = 0; g < 2 && !failed; g++) {
            for (size_t i = 0; i < groups[g].count && !failed; i++) {
                CfPkgDependency *dep = &groups[g].deps[i];
                if (dep->source != CFPKG_DEP_PATH || !dep->path) continue;
                char *abs = resolve_relative_path(unit_src, dep->path);
                if (!abs) {
                    snprintf(error, error_size, "out of memory");
                    failed = 1;
                    break;
                }
                if (pkg_unit_find(units, abs)) {
                    free(abs);
                    continue;
                }
                if (pkg_path_is_under(root_abs, abs)) {
                    char *rel = path_relative_to(root_abs, abs);
                    CfPkgManifest *m = NULL;
                    char *mname = NULL;
                    if (!rel || pkg_load_manifest_unit(abs, &m, error,
                                                       error_size) != 0) {
                        failed = 1;
                    } else if (!(mname = pkg_manifest_base(abs))) {
                        snprintf(error, error_size, "out of memory");
                        cfpkg_manifest_free(m);
                        failed = 1;
                    } else if (pkg_unit_add(units, abs, rel, m, 1, mname, 1,
                                            error, error_size) != 0) {
                        cfpkg_manifest_free(m);
                        failed = 1;
                    }
                    free(rel);
                    free(mname);
                    free(abs);
                } else {
                    CfPkgManifest *m = NULL;
                    if (pkg_load_manifest_unit(abs, &m, error, error_size) != 0) {
                        free(abs);
                        failed = 1;
                        break;
                    }
                    char *rel = fmt("vendor/%s", m->name);
                    if (!rel) {
                        snprintf(error, error_size, "out of memory");
                        cfpkg_manifest_free(m);
                        free(abs);
                        failed = 1;
                        break;
                    }
                    if (pkg_unit_find_release(units, rel)) {
                        snprintf(error, error_size,
                                 "duplicate vendored package name '%s'", m->name);
                        free(rel);
                        cfpkg_manifest_free(m);
                        free(abs);
                        failed = 1;
                        break;
                    }
                    char *dest = join_path(stage_abs, rel);
                    char *mname = pkg_manifest_base(abs);
                    int rc = 0;
                    if (!dest || !mname) {
                        snprintf(error, error_size, "out of memory");
                        rc = -1;
                    } else if (cfpkg_path_exists(dest)) {
                        snprintf(error, error_size,
                                 "cannot vendor '%s': '%s' already exists",
                                 m->name, rel);
                        rc = -1;
                    } else {
                        rc = pkg_copy_tree(abs, dest, NULL, error, error_size);
                    }
                    if (rc == 0)
                        rc = pkg_unit_add(units, abs, rel, m, 1, mname, 1,
                                          error, error_size);
                    if (rc != 0)
                        cfpkg_manifest_free(m);
                    free(mname);
                    free(dest);
                    free(rel);
                    free(abs);
                    if (rc != 0) failed = 1;
                }
            }
        }
        free(unit_src);
        if (failed) return -1;
    }
    return 0;
}

static int pkg_verify_archive(const char *argv0, const char *archive,
                              int workspace, char *error, size_t error_size) {
    char tmp[] = "/tmp/cfpkg-package-verify-XXXXXX";
    if (!mkdtemp(tmp)) {
        snprintf(error, error_size, "cannot create verify directory: %s",
                 strerror(errno));
        return -1;
    }
    char *program = strchr(argv0, '/') ? normalize_abs_path(argv0)
                                       : dup_text(argv0, strlen(argv0));
    char *extract[] = {"tar", "-xf", (char *)archive, "-C", tmp, NULL};
    int status = -1;
    if (!program || cfpkg_run_process(extract) != 0) {
        snprintf(error, error_size, "cannot extract package archive");
        goto verify_done;
    }
    fflush(NULL);
#ifdef _WIN32
    {
        char saved[CFPKG_PATH_MAX];
        int have = _getcwd(saved, (int)sizeof(saved)) != NULL;
        char *check_ws[] = {program, "check", "--workspace", NULL};
        char *check_one[] = {program, "check", NULL};
        if (_chdir(tmp) == 0 && cfpkg_run_process(workspace ? check_ws : check_one) == 0)
            status = 0;
        if (have) _chdir(saved);
    }
#else
    pid_t pid = fork();
    if (pid == 0) {
        if (chdir(tmp) != 0) _exit(1);
        char *check_ws[] = {program, "check", "--workspace", NULL};
        char *check_one[] = {program, "check", NULL};
        execvp(program, workspace ? check_ws : check_one);
        _exit(127);
    }
    if (pid > 0) {
        int result = 0;
        pid_t waited;
        do waited = waitpid(pid, &result, 0); while (waited < 0 && errno == EINTR);
        if (waited == pid && WIFEXITED(result) && WEXITSTATUS(result) == 0)
            status = 0;
    }
#endif
    if (status != 0 && !error[0])
        snprintf(error, error_size, "archive verification failed");
verify_done:
    free(program);
    char remove_error[256];
    if (cfpkg_remove_tree(tmp, remove_error, sizeof(remove_error)) != 0 &&
        status == 0) {
        snprintf(error, error_size, "%s", remove_error);
        status = -1;
    }
    return status;
}

int cfpkg_cmd_package(int argc, char **argv) {
    int status = 1;
    int list_only = 0;
    int verify = 0;
    const char *output_arg = NULL;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            package_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "--list")) {
            list_only = 1;
            continue;
        }
        if (!strcmp(arg, "--verify")) {
            verify = 1;
            continue;
        }
        if (!strcmp(arg, "--output")) {
            if (i + 1 >= argc) {
                errorf("--output requires a path");
                return 2;
            }
            output_arg = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--output=", 9)) {
            if (!arg[9]) {
                errorf("--output requires a path");
                return 2;
            }
            output_arg = arg + 9;
            continue;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        errorf("unexpected argument '%s'", arg);
        return 2;
    }
    char error[512] = {0};
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    char *root_abs = normalize_abs_path(root);
    if (!root_abs) {
        errorf("out of memory");
        free(root);
        return 1;
    }
    CfPkgManifest *manifest = NULL;
    if (load_manifest_at(root_abs, &manifest, error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(root_abs);
        free(root);
        return 1;
    }
    int is_workspace = manifest->has_workspace != 0;
    if (is_workspace && !manifest->has_package && !manifest->workspace.member_count) {
        errorf("cannot package an empty workspace manifest");
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    char *output_abs = NULL;
    if (output_arg) {
        output_abs = normalize_abs_path(output_arg);
        if (!output_abs) {
            errorf("out of memory");
            goto package_cleanup;
        }
    } else {
        char *pkg_dir = join_path(root_abs, "target/package");
        if (!pkg_dir) {
            errorf("out of memory");
            goto package_cleanup;
        }
        if (!list_only && cfpkg_mkdir_p(pkg_dir, error, sizeof(error)) != 0) {
            errorf("%s", error);
            free(pkg_dir);
            goto package_cleanup;
        }
        if (manifest->has_package) {
            size_t olen = strlen(pkg_dir) + strlen(manifest->name) +
                          strlen(manifest->version) + 16;
            output_abs = (char *)malloc(olen);
            if (output_abs)
                snprintf(output_abs, olen, "%s/%s-%s.tar", pkg_dir,
                         manifest->name, manifest->version);
        } else {
            const char *ws_name = base_name(root_abs);
            if (!*ws_name) ws_name = "workspace";
            size_t olen = strlen(pkg_dir) + strlen(ws_name) + 24;
            output_abs = (char *)malloc(olen);
            if (output_abs)
                snprintf(output_abs, olen, "%s/%s-workspace.tar", pkg_dir,
                         ws_name);
        }
        free(pkg_dir);
        if (!output_abs) {
            errorf("out of memory");
            goto package_cleanup;
        }
    }

    char stage_tmpl[] = "/tmp/cfpkg-package-XXXXXX";
    char *stage_abs = mkdtemp(stage_tmpl);
    if (!stage_abs) {
        errorf("cannot create staging directory: %s", strerror(errno));
        free(output_abs);
        goto package_cleanup;
    }
    stage_abs = dup_text(stage_tmpl, strlen(stage_tmpl));
    if (!stage_abs || pkg_copy_tree(root_abs, stage_abs, output_abs, error,
                                    sizeof(error)) != 0) {
        errorf("%s", error[0] ? error : "out of memory");
        free(stage_abs);
        free(output_abs);
        goto package_cleanup;
    }

    PkgUnitList units;
    memset(&units, 0, sizeof(units));
    char *root_manifest_name = pkg_manifest_base(root_abs);
    if (!root_manifest_name) {
        errorf("out of memory");
        goto package_units_cleanup;
    }
    if (manifest->has_package &&
        pkg_unit_add(&units, root_abs, "", manifest, 0, root_manifest_name, 1,
                     error, sizeof(error)) != 0) {
        errorf("%s", error);
        free(root_manifest_name);
        goto package_units_cleanup;
    }
    if (is_workspace) {
        char **member_dirs = NULL;
        size_t member_count = 0;
        if (expand_workspace_members(root_abs, manifest, &member_dirs,
                                     &member_count, error, sizeof(error)) != 0) {
            errorf("%s", error);
            free(root_manifest_name);
            goto package_units_cleanup;
        }
        int member_error = 0;
        for (size_t i = 0; i < member_count && !member_error; i++) {
            char *member_abs = normalize_abs_path(member_dirs[i]);
            CfPkgManifest *mm = NULL;
            char *mname = NULL;
            char *rel = member_abs ? path_relative_to(root_abs, member_abs) : NULL;
            if (!member_abs || !rel ||
                pkg_load_manifest_unit(member_abs, &mm, error,
                                       sizeof(error)) != 0 ||
                !(mname = pkg_manifest_base(member_abs)) ||
                pkg_unit_add(&units, member_abs, rel, mm, 1, mname, 1,
                             error, sizeof(error)) != 0) {
                if (!error[0]) snprintf(error, sizeof(error), "out of memory");
                if (mm && !pkg_unit_find(&units, member_abs))
                    cfpkg_manifest_free(mm);
                member_error = 1;
            }
            free(mname);
            free(rel);
            free(member_abs);
            free(member_dirs[i]);
        }
        free(member_dirs);
        if (member_error) {
            errorf("%s", error);
            free(root_manifest_name);
            goto package_units_cleanup;
        }
    }
    free(root_manifest_name);

    if (pkg_units_discover(&units, root_abs, stage_abs, error,
                           sizeof(error)) != 0) {
        errorf("%s", error);
        goto package_units_cleanup;
    }
    for (size_t i = 0; i < units.count; i++) {
        PkgUnit *unit = &units.items[i];
        PkgRewriteList rewrites;
        memset(&rewrites, 0, sizeof(rewrites));
        if (pkg_collect_rewrites(&units, unit, &rewrites, error,
                                 sizeof(error)) != 0 ||
            pkg_write_rewritten_manifest(stage_abs, unit, &rewrites, error,
                                         sizeof(error)) != 0) {
            pkg_rewrites_free(&rewrites);
            errorf("%s", error);
            goto package_units_cleanup;
        }
        pkg_rewrites_free(&rewrites);
    }

    PkgEntryList entries;
    memset(&entries, 0, sizeof(entries));
    if (package_collect_walk(stage_abs, "", NULL, &entries, error,
                             sizeof(error)) != 0) {
        errorf("%s", error);
        pkg_entries_free(&entries);
        goto package_units_cleanup;
    }
    if (list_only) {
        for (size_t i = 0; i < entries.count; i++)
            if (!entries.items[i].is_dir)
                printf("%s\n", entries.items[i].rel);
        status = 0;
    } else {
        if (ensure_parent_directory(output_abs, error, sizeof(error)) != 0) {
            errorf("%s", error);
        } else if (package_write_tar(stage_abs, &entries, output_abs, NULL,
                                     error, sizeof(error)) != 0) {
            errorf("%s", error);
        } else if (verify &&
                   pkg_verify_archive(argv[0], output_abs, is_workspace,
                                      error, sizeof(error)) != 0) {
            unlink(output_abs);
            errorf("%s", error);
        } else {
            if (manifest->has_package)
                printf("Packaged %s v%s to %s\n", manifest->name,
                       manifest->version, output_abs);
            else
                printf("Packaged workspace %s to %s\n",
                       base_name(root_abs), output_abs);
            if (verify) printf("Verified %s\n", output_abs);
            status = 0;
        }
    }
    pkg_entries_free(&entries);
package_units_cleanup:
    pkg_units_free(&units);
    char remove_error[256];
    if (cfpkg_remove_tree(stage_abs, remove_error, sizeof(remove_error)) != 0)
        (void)remove_error;
    free(stage_abs);
    free(output_abs);
package_cleanup:
    cfpkg_manifest_free(manifest);
    free(root_abs);
    free(root);
    return status;
}

/* ------------------------------------------------------------------ */
/* install                                                             */
/* ------------------------------------------------------------------ */

static void install_help(FILE *out) {
    fputs("Usage: cfpkg install [options]\n"
          "\n"
          "Build and install package binaries.\n"
          "\n"
          "Options:\n"
          "  --prefix <dir>          Native cc install prefix (default: /usr/local)\n"
          "  --destdir <dir>         Stage a native cc install under this directory\n"
          "  --root <dir>            Install prefix (default: $HOME/.local)\n"
          "  --archive <path>        Install from a package/workspace source archive\n"
          "  --workspace             Install all workspace members\n"
          "  -p, --package <name>    Install one workspace member\n"
          "  --bin <name>            Install only the named binary target\n"
          "  --profile <name>        Profile to build (default: release)\n"
          "  -r, --release           Shorthand for --profile release\n"
          "  --target <name>         Build target (default: host)\n"
          "  -f, --features <list>       Enable comma- or space-separated features\n"
          "  -n, --no-default-features   Disable the default feature set\n"
          "  -nf <list>                Combine -n and -f <list>\n"
          "  --no-features <list>    Disable named features (native cc)\n"
          "  --all-features          Enable every feature\n"
          "  --cfabric <path>        Path to the cfabric executable\n"
          "  -h, --help              Show this help\n", out);
}

static int install_copy_executable(const char *source, const char *dest,
                                   char *error, size_t error_size) {
    FILE *in = fopen(source, "rb");
    if (!in) {
        snprintf(error, error_size, "cannot read '%s': %s", source,
                 strerror(errno));
        return -1;
    }
    FILE *out = fopen(dest, "wb");
    if (!out) {
        snprintf(error, error_size, "cannot write '%s': %s", dest,
                 strerror(errno));
        fclose(in);
        return -1;
    }
    unsigned char buffer[8192];
    size_t got;
    int failed = 0;
    while ((got = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (fwrite(buffer, 1, got, out) != got) {
            failed = 1;
            break;
        }
    }
    if (ferror(in)) failed = 1;
    if (fclose(in) != 0) failed = 1;
    if (fclose(out) != 0) failed = 1;
    if (failed) {
        snprintf(error, error_size, "cannot install '%s': %s", dest,
                 strerror(errno));
        unlink(dest);
        return -1;
    }
    if (chmod(dest, 0755) != 0) {
        snprintf(error, error_size, "cannot set permissions on '%s': %s", dest,
                 strerror(errno));
        return -1;
    }
    return 0;
}

static char *install_root_abs(const BuildOptions *opts, char *error,
                              size_t error_size) {
    if (opts->root) {
        char *root = normalize_abs_path(opts->root);
        if (!root) snprintf(error, error_size, "out of memory");
        return root;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) {
        snprintf(error, error_size,
                 "cannot determine install root (use --root <dir>)");
        return NULL;
    }
    char *relative_root = join_path(home, ".local");
    char *root = relative_root ? normalize_abs_path(relative_root) : NULL;
    free(relative_root);
    if (!root) snprintf(error, error_size, "out of memory");
    return root;
}

static int install_package(const BuildOptions *opts, const char *argv0,
                           LoadedPackage pkg) {
    char error[512];
    error[0] = '\0';
    char *root_abs = install_root_abs(opts, error, sizeof(error));
    if (!root_abs) {
        errorf("%s", error);
        free_loaded(&pkg);
        return 1;
    }
    if (external_toolchain(pkg.manifest)) {
        errorf("cfpkg install does not support external toolchains");
        free(root_abs);
        free_loaded(&pkg);
        return 1;
    }
    if (pkg.manifest->use_cargo && !opts->cfabric) {
        errorf("cfpkg install does not support the Cargo toolchain");
        free(root_abs);
        free_loaded(&pkg);
        return 1;
    }
    CfPkgProfile profile;
    const CfPkgTarget *target = NULL;
    FeatureSet features;
    char *cfabric_path = NULL;
    int status = prepare_build(opts, argv0, &pkg, &profile, &target,
                               &features, &cfabric_path);
    if (status != 0) {
        free(root_abs);
        return status;
    }
    const char *backend = target->backend ? target->backend : "native";
    if (strcmp(backend, "native") != 0) {
        errorf("cfpkg install only supports native targets (target '%s' uses %s)",
               target->name, backend);
        free(cfabric_path);
        free_loaded(&pkg);
        free(root_abs);
        return 1;
    }
    const CfPkgBinary *selected_bin = NULL;
    int selected_lib = 0;
    char selection_error[256];
    if (resolve_target_selection(pkg.manifest, opts, &selected_bin,
                                 &selected_lib, selection_error,
                                 sizeof(selection_error)) != 0) {
        errorf("%s", selection_error);
        free(cfabric_path);
        free_loaded(&pkg);
        free(root_abs);
        return 1;
    }
    if (selected_lib) {
        if (strcmp(pkg.manifest->language, "rust") != 0 ||
            strcmp(backend, "native") != 0) {
            errorf("cannot install a library target");
            free(cfabric_path);
            free_loaded(&pkg);
            free(root_abs);
            return 1;
        }
        BuildSpec lspec = {1, pkg.manifest->lib_name, pkg.manifest->lib_path, 0};
        char *artifact = NULL;
        status = ensure_target_graph(&pkg, &lspec, 0, &features);
        if (status == 0)
            status = do_build(&pkg, &profile, &pkg.graph, pkg.target_base,
                              target, &features, &lspec, cfabric_path, 0, 0,
                              opts->assume_deps_checked, opts, &artifact);
        if (status != 0) {
            free(artifact);
            free(cfabric_path);
            free_loaded(&pkg);
            free(root_abs);
            return status;
        }
        char *meta_src = fmt("%s.cfrmeta", artifact);
        char *lib_dir = join_path(root_abs, "lib");
        char *dest = lib_dir && lspec.name ? fmt("%s/lib%s.o", lib_dir,
                                                  lspec.name) : NULL;
        char *meta_dest = dest ? fmt("%s.cfrmeta", dest) : NULL;
        if (!meta_src || !cfpkg_is_regular_file(meta_src) || !lib_dir ||
            !dest || !meta_dest ||
            cfpkg_mkdir_p(lib_dir, error, sizeof(error)) != 0 ||
            install_copy_executable(artifact, dest, error,
                                    sizeof(error)) != 0 ||
            install_copy_executable(meta_src, meta_dest, error,
                                    sizeof(error)) != 0) {
            errorf("%s", error[0] ? error : "out of memory");
            status = 1;
        } else {
            printf("Installed lib%s.o to %s\n", lspec.name, dest);
            status = 0;
        }
        free(meta_src);
        free(lib_dir);
        free(dest);
        free(meta_dest);
        free(artifact);
        free(cfabric_path);
        free_loaded(&pkg);
        free(root_abs);
        return status;
    }
    BuildSpec *specs = (BuildSpec *)calloc(pkg.manifest->bin_count + 1,
                                            sizeof(*specs));
    if (!specs) {
        errorf("out of memory");
        free(cfabric_path);
        free_loaded(&pkg);
        free(root_abs);
        return 1;
    }
    size_t spec_count = 0;
    if (selected_bin) {
        specs[spec_count].is_lib = 0;
        specs[spec_count].name = selected_bin->name;
        specs[spec_count].path = selected_bin->path;
        spec_count++;
    } else {
        for (size_t i = 0; i < pkg.manifest->bin_count; i++) {
            specs[spec_count].is_lib = 0;
            specs[spec_count].name = pkg.manifest->bins[i].name;
            specs[spec_count].path = pkg.manifest->bins[i].path;
            spec_count++;
        }
    }
    if (spec_count == 0) {
        errorf("package '%s' has no binary targets to install",
               pkg.manifest->name);
        free(specs);
        free(cfabric_path);
        free_loaded(&pkg);
        free(root_abs);
        return 1;
    }
    char *bin_dir = join_path(root_abs, "bin");
    if (!bin_dir) {
        errorf("out of memory");
        status = 1;
    } else if (cfpkg_mkdir_p(bin_dir, error, sizeof(error)) != 0) {
        errorf("%s", error);
        status = 1;
    } else {
        status = 0;
        for (size_t i = 0; i < spec_count; i++) {
            if (ensure_target_graph(&pkg, &specs[i], 0, &features) != 0) {
                status = 1;
                break;
            }
            char *artifact = NULL;
            status = do_build(&pkg, &profile, &pkg.graph,
                              pkg.target_base, target, &features, &specs[i],
                              cfabric_path, 0, 0, opts->assume_deps_checked, opts, &artifact);
            if (status != 0) {
                free(artifact);
                break;
            }
            char *dest = join_path(bin_dir, specs[i].name);
            if (!dest) {
                errorf("out of memory");
                free(artifact);
                status = 1;
                break;
            }
            if (install_copy_executable(artifact, dest, error,
                                        sizeof(error)) != 0) {
                errorf("%s", error);
                free(dest);
                free(artifact);
                status = 1;
                break;
            }
            printf("Installed %s to %s\n", specs[i].name, dest);
            free(dest);
            free(artifact);
        }
    }
    free(bin_dir);
    free(specs);
    free(cfabric_path);
    free_loaded(&pkg);
    free(root_abs);
    return status;
}

static int install_check_workspace_duplicates(const BuildOptions *opts) {
    if (!opts->workspace) return 0;
    char error[512];
    char *local_root = cfpkg_find_package_root(error, sizeof(error));
    if (!local_root) return 0;
    char *local_abs = normalize_abs_path(local_root);
    CfPkgManifest *local = NULL;
    if (!local_abs || load_manifest_at(local_abs, &local, error,
                                       sizeof(error)) != 0) {
        free(local_abs);
        free(local_root);
        return 0;
    }
    char *ws_root = discover_workspace_root(local_abs, local);
    CfPkgManifest *ws = NULL;
    int status = 0;
    char **dirs = NULL;
    size_t count = 0;
    if (ws_root && load_manifest_at(ws_root, &ws, error, sizeof(error)) != 0)
        ws = NULL;
    if (ws && workspace_select_dirs(ws_root, ws, 0, &dirs, &count, error,
                                    sizeof(error)) == 0) {
        DirList seen;
        memset(&seen, 0, sizeof(seen));
        for (size_t i = 0; i < count && status == 0; i++) {
            CfPkgManifest *member = NULL;
            if (load_manifest_at(dirs[i], &member, error, sizeof(error)) != 0)
                continue;
            for (size_t b = 0; b < member->bin_count && status == 0; b++) {
                const char *name = member->bins[b].name;
                if (opts->bin && strcmp(opts->bin, name) != 0) continue;
                for (size_t j = 0; j < seen.count; j++) {
                    if (!strcmp(seen.items[j], name)) {
                        errorf("multiple workspace members install binary '%s'; use -p <package>",
                               name);
                        status = 1;
                        break;
                    }
                }
                if (status == 0 && dirlist_add(&seen, name) != 0) {
                    errorf("out of memory");
                    status = 1;
                }
            }
            cfpkg_manifest_free(member);
        }
        dirlist_free(&seen);
    }
    for (size_t i = 0; i < count; i++) free(dirs[i]);
    free(dirs);
    if (ws) cfpkg_manifest_free(ws);
    free(ws_root);
    cfpkg_manifest_free(local);
    free(local_abs);
    free(local_root);
    return status;
}

static int install_extract_archive(const char *archive_arg,
                                   const char *root_arg,
                                   const char *cfabric_arg,
                                   char **out_tmp, char **out_cwd,
                                   char **out_root,
                                   char **out_cfabric,
                                   char *error, size_t error_size) {
    *out_tmp = NULL;
    *out_cwd = NULL;
    *out_root = NULL;
    *out_cfabric = NULL;
    char *archive = normalize_abs_path(archive_arg);
    if (!archive) {
        snprintf(error, error_size, "out of memory");
        return -1;
    }
    char tmp[] = "/tmp/cfpkg-install-XXXXXX";
    if (!mkdtemp(tmp)) {
        snprintf(error, error_size, "cannot create install temp dir: %s",
                 strerror(errno));
        free(archive);
        return -1;
    }
    char *tmp_abs = dup_text(tmp, strlen(tmp));
    char *extract[] = {"tar", "-xf", archive, "-C", tmp, NULL};
    if (!tmp_abs || cfpkg_run_process(extract) != 0) {
        snprintf(error, error_size, "cannot extract archive '%s'", archive_arg);
        free(tmp_abs);
        free(archive);
        return -1;
    }
    free(archive);
    char *root = dup_text(tmp_abs, strlen(tmp_abs));
    for (;;) {
        char *m1 = join_path(root, "cfabric.toml");
        char *m2 = join_path(root, "cfpkg.toml");
        int have = (m1 && cfpkg_is_regular_file(m1)) ||
                   (m2 && cfpkg_is_regular_file(m2));
        free(m1);
        free(m2);
        if (have) break;
        DIR *dir = opendir(root);
        if (!dir) {
            snprintf(error, error_size, "archive has no package manifest");
            free(root);
            free(tmp_abs);
            return -1;
        }
        char *only = NULL;
        int only_dirs = 0;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
                continue;
            char *candidate = join_path(root, ent->d_name);
            struct stat st;
            if (candidate && stat(candidate, &st) == 0 &&
                S_ISDIR(st.st_mode)) {
                only_dirs++;
                free(only);
                only = dup_text(candidate, strlen(candidate));
            }
            free(candidate);
        }
        closedir(dir);
        if (only_dirs != 1 || !only) {
            snprintf(error, error_size, "archive has no package manifest");
            free(only);
            free(root);
            free(tmp_abs);
            return -1;
        }
        free(root);
        root = only;
    }
    char cwd[4096];
    char *saved = getcwd(cwd, sizeof(cwd)) ? dup_text(cwd, strlen(cwd)) : NULL;
    if (!saved) {
        snprintf(error, error_size, "cannot determine current directory: %s",
                 strerror(errno));
        free(root);
        free(tmp_abs);
        return -1;
    }
    if (root_arg) {
        *out_root = normalize_abs_path(root_arg);
        if (!*out_root) {
            snprintf(error, error_size, "out of memory");
            free(saved);
            free(root);
            free(tmp_abs);
            return -1;
        }
    }
    if (cfabric_arg) {
        *out_cfabric = normalize_abs_path(cfabric_arg);
        if (!*out_cfabric) {
            snprintf(error, error_size, "out of memory");
            free(*out_root);
            *out_root = NULL;
            free(saved);
            free(root);
            free(tmp_abs);
            return -1;
        }
    }
    *out_tmp = tmp_abs;
    *out_cwd = saved;
    if (chdir(root) != 0) {
        snprintf(error, error_size, "cannot enter extracted archive: %s",
                 strerror(errno));
        free(*out_tmp); *out_tmp = NULL;
        free(*out_cwd); *out_cwd = NULL;
        free(*out_root); *out_root = NULL;
        free(*out_cfabric); *out_cfabric = NULL;
        free(root);
        return -1;
    }
    free(root);
    return 0;
}

int cfpkg_cmd_install(int argc, char **argv, const char *argv0) {
    BuildOptions opts;
    char error[512];
    if (parse_build_options(argc, argv, 0, 1, &opts, error,
                            sizeof(error)) != 0) {
        errorf("%s", error);
        return 2;
    }
    if (opts.help) {
        install_help(stdout);
        return 0;
    }
    if (!opts.profile && !opts.release) opts.release = 1;
    char *tmp = NULL, *saved_cwd = NULL;
    char *archive_root = NULL, *archive_cfabric = NULL;
    if (opts.archive) {
        if (install_extract_archive(opts.archive, opts.root, opts.cfabric,
                                    &tmp, &saved_cwd, &archive_root,
                                    &archive_cfabric, error,
                                    sizeof(error)) != 0) {
            errorf("%s", error);
            return 1;
        }
        opts.archive = NULL;
        if (archive_root) opts.root = archive_root;
        if (archive_cfabric) opts.cfabric = archive_cfabric;
    }
    int status = install_check_workspace_duplicates(&opts);
    if (status == 0)
        status = dispatch_command(CMD_INSTALL, argc, argv, &opts, argv0);
    if (tmp) {
        if (saved_cwd && chdir(saved_cwd) != 0) {
            errorf("cannot restore working directory '%s': %s", saved_cwd,
                   strerror(errno));
            if (status == 0) status = 1;
        }
        char remove_error[256];
        if (cfpkg_remove_tree(tmp, remove_error, sizeof(remove_error)) != 0 &&
            status == 0) {
            errorf("%s", remove_error);
            status = 1;
        }
    }
    free(archive_root);
    free(archive_cfabric);
    free(saved_cwd);
    free(tmp);
    return status;
}

/* ------------------------------------------------------------------ */
/* fetch / update / publish                                            */
/* ------------------------------------------------------------------ */

static void fetch_help(FILE *out) {
    fputs("Usage: cfpkg fetch [options]\n"
          "\n"
          "Resolve and download package dependencies into the local caches.\n"
          "\n"
          "Options:\n"
          "  --locked                Require and respect an existing cfpkg.lock\n"
          "  --dry-run               Resolve without writing cfpkg.lock\n"
          "  --offline               Disable network access\n"
          "  -h, --help              Show this help\n", out);
}

static int fetch_update_common(int argc, char **argv, int update) {
    int locked = 0, dry_run = 0, offline = 0;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fetch_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "--locked")) { locked = 1; continue; }
        if (!strcmp(arg, "--dry-run")) { dry_run = 1; continue; }
        if (!strcmp(arg, "--offline")) { offline = 1; continue; }
        if (arg[0] == '-' && arg[1]) {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        if (update) continue; /* update accepts package names; refresh graph */
        errorf("unexpected argument '%s'", arg);
        return 2;
    }
    if (update && locked) {
        errorf("--locked cannot be combined with update");
        return 2;
    }
    char error[512];
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    char *lock_path = join_path(root, "cfpkg.lock");
    if (!lock_path) {
        errorf("out of memory");
        free(root);
        return 1;
    }
    if (locked && !cfpkg_is_regular_file(lock_path)) {
        errorf("--locked requires an existing cfpkg.lock");
        free(lock_path);
        free(root);
        return 1;
    }
    char *old_offline = NULL;
    const char *env_offline = getenv("CFPKG_OFFLINE");
    if (offline) {
        if (env_offline) old_offline = dup_text(env_offline, strlen(env_offline));
        setenv("CFPKG_OFFLINE", "1", 1);
    }
    const char *env_ignore = getenv("CFPKG_IGNORE_LOCK");
    char *old_ignore = env_ignore ? dup_text(env_ignore, strlen(env_ignore)) : NULL;
    if (update) setenv("CFPKG_IGNORE_LOCK", "1", 1);
    int saved_suppress = g_suppress_lockfile;
    if (dry_run || locked) g_suppress_lockfile = 1;
    LoadedPackage pkg;
    int status = load_build_package(&pkg, 0);
    if (status == 0) {
        printf("%s %s v%s\n",
               update ? (dry_run ? "Would update" : "Updated") :
                        (dry_run ? "Would fetch" : "Fetched"),
               pkg.manifest->name, pkg.manifest->version);
        free_loaded(&pkg);
    }
    g_suppress_lockfile = saved_suppress;
    if (update) {
        if (old_ignore) { setenv("CFPKG_IGNORE_LOCK", old_ignore, 1); free(old_ignore); }
        else unsetenv("CFPKG_IGNORE_LOCK");
    }
    if (offline) {
        if (old_offline) { setenv("CFPKG_OFFLINE", old_offline, 1); free(old_offline); }
        else unsetenv("CFPKG_OFFLINE");
    }
    free(lock_path);
    free(root);
    return status;
}

int cfpkg_cmd_fetch(int argc, char **argv) {
    return fetch_update_common(argc, argv, 0);
}

int cfpkg_cmd_update(int argc, char **argv) {
    return fetch_update_common(argc, argv, 1);
}

static void publish_help(FILE *out) {
    fputs("Usage: cfpkg publish --local [options]\n"
          "\n"
          "Publish a source crate to a local file registry.\n"
          "\n"
          "Options:\n"
          "  --local                     Publish to a local registry\n"
          "  --registry-dir <dir>        Registry root (default: $CFPKG_LOCAL_REGISTRY or $CFPKG_HOME/registry/local)\n"
          "  -h, --help                  Show this help\n", out);
}

static void publish_sparse_path(const char *name, char *out, size_t out_size) {
    size_t n = strlen(name);
    if (n == 1) snprintf(out, out_size, "1/%s", name);
    else if (n == 2) snprintf(out, out_size, "2/%s", name);
    else if (n == 3) snprintf(out, out_size, "3/%c/%s", name[0], name);
    else snprintf(out, out_size, "%c%c/%c%c/%s", name[0], name[1], name[2],
                  name[3], name);
}

int cfpkg_cmd_publish(int argc, char **argv) {
    int local = 0;
    const char *registry_arg = NULL;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            publish_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "--local")) { local = 1; continue; }
        if (!strcmp(arg, "--registry-dir")) {
            if (i + 1 >= argc) {
                errorf("--registry-dir requires a directory");
                return 2;
            }
            registry_arg = argv[++i];
            continue;
        }
        if (!strncmp(arg, "--registry-dir=", 15)) {
            registry_arg = arg + 15;
            continue;
        }
        if (arg[0] == '-' && arg[1]) {
            errorf("unknown option '%s'", arg);
            return 2;
        }
        errorf("unexpected argument '%s'", arg);
        return 2;
    }
    if (!local) {
        errorf("cfpkg publish currently requires --local");
        return 2;
    }
    char error[512];
    char *root = cfpkg_find_package_root(error, sizeof(error));
    if (!root) {
        errorf("%s", error);
        return 1;
    }
    char *root_abs = normalize_abs_path(root);
    CfPkgManifest *manifest = NULL;
    if (!root_abs || load_manifest_at(root_abs, &manifest, error,
                                      sizeof(error)) != 0) {
        errorf("%s", error[0] ? error : "out of memory");
        free(root_abs);
        free(root);
        return 1;
    }
    if (!manifest->has_package) {
        errorf("cannot publish a virtual workspace manifest");
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    char *registry = NULL;
    if (registry_arg) registry = normalize_abs_path(registry_arg);
    else if (getenv("CFPKG_LOCAL_REGISTRY") && *getenv("CFPKG_LOCAL_REGISTRY"))
        registry = normalize_abs_path(getenv("CFPKG_LOCAL_REGISTRY"));
    else {
        char *home = NULL;
        const char *env_home = getenv("CFPKG_HOME");
        if (env_home && *env_home) home = dup_text(env_home, strlen(env_home));
        else {
            const char *uhome = getenv("HOME");
            if (uhome && *uhome) {
                char *cache = join_path(uhome, ".cache/cfpkg");
                home = cache;
            }
        }
        char *rel = home ? join_path(home, "registry/local") : NULL;
        registry = rel ? normalize_abs_path(rel) : NULL;
        free(rel);
        free(home);
    }
    if (!registry) {
        errorf("out of memory");
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    char tmp[] = "/tmp/cfpkg-publish-XXXXXX";
    if (!mkdtemp(tmp)) {
        errorf("cannot create publish staging directory: %s", strerror(errno));
        free(registry);
        cfpkg_manifest_free(manifest);
        free(root_abs);
        free(root);
        return 1;
    }
    char *tmp_abs = dup_text(tmp, strlen(tmp));
    char *archive_tmp = tmp_abs ? fmt("%s/%s-%s.tar.gz", tmp_abs,
                                       manifest->name, manifest->version) : NULL;
    char *dist_argv[] = {"cfpkg", "dist", "--output", archive_tmp, NULL};
    int status = 1;
    if (!tmp_abs || !archive_tmp ||
        cfpkg_cmd_dist(4, dist_argv) != 0 ||
        !cfpkg_is_regular_file(archive_tmp)) {
        errorf("cannot build publish archive for %s", manifest->name);
        goto publish_done;
    }
    char checksum[65];
    if (hash_file_hex(archive_tmp, checksum, error, sizeof(error)) != 0) {
        errorf("%s", error);
        goto publish_done;
    }
    char sparse[256];
    publish_sparse_path(manifest->name, sparse, sizeof(sparse));
    char *index_rel = fmt("index/%s", sparse);
    char *crate_rel = fmt("crates/%s/%s-%s.crate", manifest->name,
                          manifest->name, manifest->version);
    char *index_path = index_rel ? join_path(registry, index_rel) : NULL;
    char *crate_path = crate_rel ? join_path(registry, crate_rel) : NULL;
    char *index_dir = NULL;
    if (index_path) {
        char *copy = dup_text(index_path, strlen(index_path));
        if (copy) {
            char *slash = strrchr(copy, '/');
            if (slash) { *slash = '\0'; index_dir = copy; }
            else free(copy);
        }
    }
    char *crate_dir = NULL;
    if (crate_path) {
        char *copy = dup_text(crate_path, strlen(crate_path));
        if (copy) {
            char *slash = strrchr(copy, '/');
            if (slash) { *slash = '\0'; crate_dir = copy; }
            else free(copy);
        }
    }
    if (!index_path || !crate_path || !index_dir || !crate_dir ||
        cfpkg_mkdir_p(index_dir, error, sizeof(error)) != 0 ||
        cfpkg_mkdir_p(crate_dir, error, sizeof(error)) != 0) {
        errorf("%s", error[0] ? error : "out of memory");
        goto publish_cleanup_paths;
    }
    {
        char *data = NULL;
        size_t length = 0;
        if (cfpkg_read_file(archive_tmp, &data, &length, error,
                            sizeof(error)) != 0 ||
            cfpkg_write_file_atomic(crate_path, data, length, error,
                                    sizeof(error)) != 0) {
            errorf("%s", error);
            free(data);
            goto publish_cleanup_paths;
        }
        free(data);
    }
    {
        char line[512];
        int ll = snprintf(line, sizeof(line),
                          "{\"name\":\"%s\",\"vers\":\"%s\",\"deps\":[],\"cksum\":\"%s\",\"yanked\":false}\n",
                          manifest->name, manifest->version, checksum);
        char *existing = NULL;
        size_t existing_len = 0;
        if (cfpkg_is_regular_file(index_path)) {
            char read_error[128];
            (void)cfpkg_read_file(index_path, &existing, &existing_len,
                                  read_error, sizeof(read_error));
        }
        CmdText idx;
        memset(&idx, 0, sizeof(idx));
        if (existing) {
            char vers_key[256];
            snprintf(vers_key, sizeof(vers_key), "\"vers\":\"%s\"",
                     manifest->version);
            const char *p = existing, *end = existing + existing_len;
            while (p < end) {
                const char *nl = memchr(p, '\n', (size_t)(end - p));
                const char *line_end = nl ? nl : end;
                size_t llen = (size_t)(line_end - p);
                char *copy = dup_text(p, llen);
                if (copy && !strstr(copy, vers_key)) {
                    cmd_text_append(&idx, "%.*s\n", (int)llen, p);
                }
                free(copy);
                if (!nl) break;
                p = nl + 1;
            }
            free(existing);
        }
        cmd_text_append(&idx, "%s", line);
        if (idx.failed || ll <= 0 ||
            cfpkg_write_file_atomic(index_path, idx.data ? idx.data : "",
                                    idx.length, error, sizeof(error)) != 0) {
            errorf("%s", error[0] ? error : "out of memory");
            free(idx.data);
            goto publish_cleanup_paths;
        }
        free(idx.data);
    }
    printf("Published %s v%s to local registry %s\n", manifest->name,
           manifest->version, registry);
    status = 0;
publish_cleanup_paths:
    free(index_dir);
    free(crate_dir);
    free(index_path);
    free(crate_path);
    free(index_rel);
    free(crate_rel);
publish_done:
    if (tmp_abs) {
        char rm_error[128];
        (void)cfpkg_remove_tree(tmp_abs, rm_error, sizeof(rm_error));
    }
    free(archive_tmp);
    free(tmp_abs);
    free(registry);
    cfpkg_manifest_free(manifest);
    free(root_abs);
    free(root);
    return status;
}
