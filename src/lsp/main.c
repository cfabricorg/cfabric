#include "server.h"

#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 1) {
        fputs("Usage: cflsp\n", stderr);
        return 1;
    }
    return cf_lsp_run(argv[0]);
}
