#include "cfpkg.h"

#include <stdio.h>
#include <string.h>

static void print_help(FILE *out) {
    fputs("Usage: cfpkg <command> [options]\n"
          "\n"
          "Commands:\n"
          "  help       Show this help\n"
          "  version    Print the cfpkg version\n"
          "\n"
          "Options:\n"
          "  -h, --help     Show this help\n"
          "  -V, --version  Print the cfpkg version\n"
          "\n"
          "cfpkg is the cfabric package and build tool.\n",
          out);
}

static int extra_argument(const char *command, int argc, char **argv) {
    if (argc <= 2) return 0;
    fprintf(stderr, "cfpkg: error: unexpected argument '%s' for '%s'\n",
            argv[2], command);
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_help(stderr);
        return 2;
    }
    const char *arg = argv[1];
    if (!strcmp(arg, "help") || !strcmp(arg, "-h") || !strcmp(arg, "--help")) {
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
