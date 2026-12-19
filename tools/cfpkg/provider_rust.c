#include "provider_rust.h"

#include "manifest.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rust_validate(const CfPkgManifest *manifest, char *error,
                         size_t error_size) {
    if (strcmp(manifest->kind, "bin") != 0) {
        if (error && error_size)
            snprintf(error, error_size,
                     "package kind '%s' is not supported by the Rust provider yet",
                     manifest->kind);
        return -1;
    }
    return 0;
}

static int rust_build(const CfPkgManifest *manifest, const CfPkgProfile *profile,
                      const char *cfabric_path, const char *output_path,
                      char *error, size_t error_size) {
    size_t capacity = 8 + profile->flag_count;
    char **argv = (char **)calloc(capacity, sizeof(*argv));
    if (!argv) {
        if (error && error_size) snprintf(error, error_size, "out of memory");
        return 1;
    }
    size_t argc = 0;
    argv[argc++] = (char *)cfabric_path;
    if (profile->debug) argv[argc++] = (char *)"-g";
    for (size_t i = 0; i < profile->flag_count; i++)
        argv[argc++] = profile->flags[i];
    argv[argc++] = (char *)"-o";
    argv[argc++] = (char *)output_path;
    argv[argc++] = manifest->bin_path;
    argv[argc] = NULL;

    int status = cfpkg_run_process(argv);
    free(argv);
    if (status < 0) {
        if (error && error_size)
            snprintf(error, error_size, "failed to start cfabric");
        return 1;
    }
    if (status != 0) return status;
    if (!cfpkg_is_regular_file(output_path)) {
        if (error && error_size)
            snprintf(error, error_size,
                     "cfabric reported success but did not produce '%s'",
                     output_path);
        return 1;
    }
    return 0;
}

const CfPkgProvider cfpkg_provider_rust = {
    .language = "rust",
    .description = "Rust frontend (whole-graph single TU)",
    .validate = rust_validate,
    .build = rust_build,
};
