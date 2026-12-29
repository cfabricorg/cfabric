#include "native.h"
#include "fmt.h"
#include "cfpkg.h"
#include "commands.h"
#include "feature_query.h"
#include "import_cargo.h"
#include "kernel.h"
#include "import_pyproject.h"
#include "import_requirements.h"
#include "provider.h"
#include "provider_python.h"
#include "provider_rust.h"

#include <stdio.h>
#include <string.h>

static void print_help(FILE *out) {
    fputs("Usage: cfpkg <command> [options]\n"
          "\n"
          "Uses cfpkg.toml, falling back to cfabric.toml in the same directory.\n"
          "\n"
          "Commands:\n"
          "  new <path>       Create a new binary package\n"
          "  init [path]      Create a package in an existing directory\n"
          "  build, b         Build the package\n"
          "  run, r           Build and run the executable\n"
          "  check, c         Type-check the package without building an artifact\n"
          "  test, t          Build and run the package's tests\n"
          "  task <name>      Run a native build task and its prerequisites\n"
          "  tasks            List native build tasks\n"
          "  clean            Remove the package's target directory\n"
          "  tree             Show the dependency tree\n"
          "  fmt              Format source files or check their formatting\n"
          "  features         Inspect package features and their activation\n"
          "  metadata         Print package metadata as JSON\n"
          "  add              Add a path dependency to cfpkg.toml\n"
          "  remove           Remove a dependency from cfpkg.toml\n"
          "  distcheck        Build and verify an extracted release\n"
          "  dist             Create a versioned source release and checksum\n"
          "  package          Create a source archive for a standalone package\n"
          "  install          Build and install package binaries\n"
          "  uninstall        Remove files installed by a native cc build\n"
          "  fetch            Resolve and download package dependencies\n"
          "  update           Re-resolve dependencies and refresh cfpkg.lock\n"
          "  publish          Publish a source crate to a local registry\n"
          "  import <source>  Import from cargo, swiftpm, pyproject, requirements, v or cpan\n"
          "  kernel           Build OS kernels (linux config, microkernel test OS, internal tools)\n"
          "  help             Show this help\n"
          "  version          Print the cfpkg version\n"
          "\n"
          "Options:\n"
          "  -h, --help       Show this help\n"
          "  -V, --version    Print the cfpkg version\n"
          "\n"
          "cfpkg is the cfabric package and build tool.\n",
          out);
}

static int native_help(const char *command) {
    if (!strcmp(command, "task"))
        puts("Usage: cfpkg task <name> [-jN] [--profile NAME] [--target NAME] [--dry-run] [--explain]");
    else if (!strcmp(command, "tasks"))
        puts("Usage: cfpkg tasks");
    else if (!strcmp(command, "uninstall"))
        puts("Usage: cfpkg uninstall [--prefix DIR] [--destdir DIR] [--dry-run]");
    else if (!strcmp(command, "kernel"))
        puts("Usage: cfpkg kernel linux config <srcdir>\n"
             "       cfpkg kernel linux build [--dry-run] [-jN] <srcdir>\n"
             "       cfpkg kernel microkernel list [srcdir]\n"
             "       cfpkg kernel microkernel build [--arch=NAME ...] [--release] [--dry-run] [-jN] [--cfabric PATH] [srcdir]\n"
             "       cfpkg kernel microkernel test [--arch=NAME ...] [--release] [--dry-run] [-jN] [--timeout=S] [--require-all] [--cfabric PATH] [srcdir]\n"
             "       cfpkg kernel microkernel run <arch> [--release] [--cfabric PATH] [srcdir]\n"
             "       cfpkg kernel tool ar <out.a> <obj>...\n"
             "       cfpkg kernel tool objcopy-binary <in> <out> [section ...]\n"
             "       cfpkg kernel tool gzip <in> <out>\n"
             "       cfpkg kernel tool mkpiggy <piggy.gz> <out.S>");
    else return 0;
    return 1;
}

static const char *command_name(const char *arg) {
    if (!strcmp(arg, "b")) return "build";
    if (!strcmp(arg, "r")) return "run";
    if (!strcmp(arg, "c")) return "check";
    if (!strcmp(arg, "t")) return "test";
    return arg;
}

static int extra_argument(const char *command, int argc, char **argv) {
    if (argc <= 2) return 0;
    fprintf(stderr, "cfpkg: error: unexpected argument '%s' for '%s'\n",
            argv[2], command);
    return 1;
}

static int cmd_import(int argc, char **argv) {
    const char *usage =
        "Usage: cfpkg import <source> [options] [path]\n"
        "  cargo         Convert Cargo.toml to cfpkg.toml\n"
        "  swiftpm       Convert a local SwiftPM executable to cfpkg.toml\n"
        "  pyproject     Convert pyproject.toml to cfpkg.toml\n"
        "  requirements  Fetch PyPI dependencies from requirements.txt into vendor/\n"
        "  v             Convert a V module (v.mod) to cfpkg.toml\n"
        "  cpan          Convert Perl META.json or cpanfile to cfpkg.toml\n"
        "Run 'cfpkg import <source> --help' for source-specific options.\n";
    if (argc < 3) {
        fputs(usage, stderr);
        return 2;
    }
    const char *source = argv[2];
    if (!strcmp(source, "-h") || !strcmp(source, "--help")) {
        fputs(usage, stdout);
        return 0;
    }
    if (!strcmp(source, "v") || !strcmp(source, "vmod") || !strcmp(source, "vlang"))
        return cfpkg_cmd_import_module(argc - 1, argv + 1, 0);
    if (!strcmp(source, "cpan")) return cfpkg_cmd_import_module(argc - 1, argv + 1, 1);
    if (!strcmp(source, "cargo")) return cfpkg_cmd_import_cargo(argc - 1, argv + 1);
    if (!strcmp(source, "swiftpm")) return cfpkg_cmd_import_swiftpm(argc - 1, argv + 1);
    if (!strcmp(source, "pyproject")) return cfpkg_cmd_import_pyproject(argc - 1, argv + 1);
    if (!strcmp(source, "requirements")) return cfpkg_cmd_import_requirements(argc - 1, argv + 1);
    fprintf(stderr, "cfpkg: error: unknown import source '%s'\n", source);
    fputs(usage, stderr);
    return 2;
}

int main(int argc, char **argv) {
    cfpkg_provider_registry_reset();
    cfpkg_provider_register(&cfpkg_provider_rust);
    cfpkg_provider_register(&cfpkg_provider_python);
    cfpkg_register_generic_providers();

    if (argc < 2) {
        print_help(stderr);
        return 2;
    }
    const char *arg = command_name(argv[1]);
    if (!strcmp(arg, "help")) {
        if (argc == 2) {
            print_help(stdout);
            return 0;
        }
        if (argc == 4 && !strcmp(argv[2], "import")) {
            char *args[] = {argv[0], argv[2], argv[3], "--help", NULL};
            return cmd_import(argc, args);
        }
        if (argc != 3) {
            fprintf(stderr, "cfpkg: error: unexpected argument '%s' for 'help'\n",
                    argv[3]);
            return 2;
        }
        const char *cmd = command_name(argv[2]);
        if (!strcmp(cmd, "help")) {
            print_help(stdout);
            return 0;
        }
        if (!strcmp(cmd, "version")) {
            printf("%s %s\n", CFPKG_NAME, CFPKG_VERSION);
            return 0;
        }
        if (native_help(cmd)) return 0;
        char *sub_argv[4] = {argv[0], (char *)cmd, (char *)"--help", NULL};
        int sub_argc = 3;
        if (!strcmp(cmd, "import")) return cmd_import(sub_argc, sub_argv);
        if (!strcmp(cmd, "new")) return cfpkg_cmd_new(sub_argc, sub_argv);
        if (!strcmp(cmd, "init")) return cfpkg_cmd_init(sub_argc, sub_argv);
        if (!strcmp(cmd, "build"))
            return cfpkg_cmd_build(sub_argc, sub_argv, argv[0]);
        if (!strcmp(cmd, "run"))
            return cfpkg_cmd_run(sub_argc, sub_argv, argv[0]);
        if (!strcmp(cmd, "check"))
            return cfpkg_cmd_check(sub_argc, sub_argv, argv[0]);
        if (!strcmp(cmd, "test"))
            return cfpkg_cmd_test(sub_argc, sub_argv, argv[0]);
        if (!strcmp(cmd, "clean")) return cfpkg_cmd_clean(sub_argc, sub_argv);
        if (!strcmp(cmd, "tree")) return cfpkg_cmd_tree(sub_argc, sub_argv);
        if (!strcmp(cmd, "fmt")) return cfpkg_cmd_fmt(sub_argc, sub_argv);
        if (!strcmp(cmd, "features")) return cfpkg_cmd_features(sub_argc, sub_argv, 0);
        if (!strcmp(cmd, "metadata"))
            return cfpkg_cmd_metadata(sub_argc, sub_argv);
        if (!strcmp(cmd, "add")) return cfpkg_cmd_add(sub_argc, sub_argv);
        if (!strcmp(cmd, "remove")) return cfpkg_cmd_remove(sub_argc, sub_argv);
        if (!strcmp(cmd, "dist") || !strcmp(cmd, "distcheck")) return cfpkg_cmd_dist(sub_argc, sub_argv);
        if (!strcmp(cmd, "package"))
            return cfpkg_cmd_package(sub_argc, sub_argv);
        if (!strcmp(cmd, "install"))
            return cfpkg_cmd_install(sub_argc, sub_argv, argv[0]);
        if (!strcmp(cmd, "fetch")) return cfpkg_cmd_fetch(sub_argc, sub_argv);
        if (!strcmp(cmd, "update")) return cfpkg_cmd_update(sub_argc, sub_argv);
        if (!strcmp(cmd, "publish")) return cfpkg_cmd_publish(sub_argc, sub_argv);
        fprintf(stderr, "cfpkg: error: unknown command '%s'\n"
                        "Try 'cfpkg --help'.\n",
                cmd);
        return 2;
    }
    if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
        if (extra_argument(arg, argc, argv)) return 2;
        print_help(stdout);
        return 0;
    }
    if (!strcmp(arg, "version") || !strcmp(arg, "-V") ||
        !strcmp(arg, "--version")) {
        if (extra_argument(arg, argc, argv)) return 2;
        printf("%s %s\n", CFPKG_NAME, CFPKG_VERSION);
        return 0;
    }
    if (argc == 3 && (!strcmp(argv[2], "--help") || !strcmp(argv[2], "-h")) &&
        native_help(arg)) return 0;
    if (!strcmp(arg, "fmt")) return cfpkg_cmd_fmt(argc, argv);
    if (!strcmp(arg, "kernel")) return cfpkg_cmd_kernel(argc, argv);
    int native = cfpkg_native(argc, argv, arg);
    if (native >= 0) return native;
    if (!strcmp(arg, "task") || !strcmp(arg, "tasks") || !strcmp(arg, "uninstall")) {
        fprintf(stderr, "cfpkg: %s requires a C package with toolchain = \"cc\"\n", arg);
        return 1;
    }
    if (!strcmp(arg, "new")) return cfpkg_cmd_new(argc, argv);
    if (!strcmp(arg, "init")) return cfpkg_cmd_init(argc, argv);
    if (!strcmp(arg, "build")) return cfpkg_cmd_build(argc, argv, argv[0]);
    if (!strcmp(arg, "run")) return cfpkg_cmd_run(argc, argv, argv[0]);
    if (!strcmp(arg, "check")) return cfpkg_cmd_check(argc, argv, argv[0]);
    if (!strcmp(arg, "test")) return cfpkg_cmd_test(argc, argv, argv[0]);
    if (!strcmp(arg, "clean")) return cfpkg_cmd_clean(argc, argv);
    if (!strcmp(arg, "tree")) return cfpkg_cmd_tree(argc, argv);
    if (!strcmp(arg, "features")) return cfpkg_cmd_features(argc, argv, 0);
    if (!strcmp(arg, "metadata")) return cfpkg_cmd_metadata(argc, argv);
    if (!strcmp(arg, "add")) return cfpkg_cmd_add(argc, argv);
    if (!strcmp(arg, "remove")) return cfpkg_cmd_remove(argc, argv);
    if (!strcmp(arg, "dist") || !strcmp(arg, "distcheck")) return cfpkg_cmd_dist(argc, argv);
    if (!strcmp(arg, "package")) return cfpkg_cmd_package(argc, argv);
    if (!strcmp(arg, "install")) return cfpkg_cmd_install(argc, argv, argv[0]);
    if (!strcmp(arg, "fetch")) return cfpkg_cmd_fetch(argc, argv);
    if (!strcmp(arg, "update")) return cfpkg_cmd_update(argc, argv);
    if (!strcmp(arg, "publish")) return cfpkg_cmd_publish(argc, argv);
    if (!strcmp(arg, "import")) return cmd_import(argc, argv);
    if (arg[0] == '-') {
        fprintf(stderr, "cfpkg: error: unknown option '%s'\n"
                        "Try 'cfpkg --help'.\n",
                arg);
    } else {
        fprintf(stderr, "cfpkg: error: unknown command '%s'\n"
                        "Try 'cfpkg --help'.\n",
                arg);
    }
    return 2;
}
