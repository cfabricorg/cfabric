#define _POSIX_C_SOURCE 200809L
#include "commands.h"
#include "manifest.h"
#include "util.h"
#include "../../src/lsp/json.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int read_swiftpm(Json *doc, char **data, char **args) {
    size_t length;
    if (cfpkg_run_capture(args, data, &length) || !*data || !json_parse(doc, *data)) {
        fprintf(stderr, "cfpkg: cannot read swift package %s output\n", args[4]);
        return 0;
    }
    return 1;
}

static size_t only_item(const Json *j, size_t array) {
    size_t item = json_first(j, array);
    return item && !json_next(j, array, item) ? item : 0;
}

static int matches(const Json *j, size_t obj, const char *key, const char *value) {
    char *s = json_string(j, json_get(j, obj, key));
    int ok = s && !strcmp(s, value);
    free(s);
    return ok;
}

/* dump-package carries linker settings. describe resolves SwiftPM's source
 * layout, including custom target paths and exclusions. */
static int convert(FILE *out, char *dir) {
    char *dump[] = {"swift", "package", "--package-path", dir, "dump-package", NULL};
    char *describe[] = {"swift", "package", "--package-path", dir, "describe", "--type", "json", NULL};
    Json j = {0}, d = {0};
    char *raw = NULL, *layout = NULL, *name = NULL, *bin = NULL, *path = NULL, *src = NULL;
    int ok = 0;
    if (!read_swiftpm(&j, &raw, dump)) goto done;
    size_t target = only_item(&j, json_get(&j, 1, "targets"));
    if (!matches(&j, target, "type", "executable") ||
        json_first(&j, json_get(&j, 1, "dependencies")) ||
        json_first(&j, json_get(&j, target, "dependencies")) ||
        json_first(&j, json_get(&j, target, "resources")) ||
        json_first(&j, json_get(&j, target, "pluginUsages"))) {
        fprintf(stderr, "cfpkg: expected one SwiftPM executable target without dependencies, resources or plugins\n");
        goto done;
    }
    name = json_string(&j, json_get(&j, 1, "name"));
    bin = json_string(&j, json_get(&j, target, "name"));
    if (!cfpkg_valid_package_name(name) || !cfpkg_valid_package_name(bin)) {
        fprintf(stderr, "cfpkg: unsupported SwiftPM package or target name\n");
        goto done;
    }
    fprintf(out, "[package]\nname = \"%s\"\nversion = \"0.1.0\"\nlanguage = \"swift\"\n", name);
    size_t settings = json_get(&j, target, "settings");
    size_t first = json_first(&j, settings);
    for (size_t s = first; s; s = json_next(&j, settings, s)) {
        size_t kind = json_get(&j, s, "kind");
        size_t framework = json_get(&j, kind, "linkedFramework");
        char *fw = json_string(&j, json_get(&j, framework, "_0"));
        if (!matches(&j, s, "tool", "linker") || json_get(&j, s, "condition") ||
            !cfpkg_valid_package_name(fw)) {
            free(fw);
            fprintf(stderr, "cfpkg: only unconditional linkedFramework settings are supported\n");
            goto done;
        }
        fprintf(out, "%s\"%s\"", s == first ? "frameworks = [" : ", ", fw);
        free(fw);
    }
    if (first) fputs("]\n", out);
    if (!read_swiftpm(&d, &layout, describe)) goto done;
    size_t resolved = only_item(&d, json_get(&d, 1, "targets"));
    path = json_string(&d, json_get(&d, resolved, "path"));
    src = json_string(&d, only_item(&d, json_get(&d, resolved, "sources")));
    if (!matches(&d, resolved, "name", bin) || !path || !src ||
        !strrchr(src, '.') || strcmp(strrchr(src, '.'), ".swift")) {
        fprintf(stderr, "cfpkg: expected one Swift source file in target '%s'\n", bin);
        goto done;
    }
    char file[CFPKG_PATH_MAX];
    if (snprintf(file, sizeof(file), "%s%s%s", !strcmp(path, ".") ? "" : path,
                 !strcmp(path, ".") ? "" : "/", src) >= (int)sizeof(file)) {
        fprintf(stderr, "cfpkg: Swift source path too long\n");
        goto done;
    }
    fprintf(out, "\n[[bin]]\nname = \"%s\"\npath = ", bin);
    json_quote(out, file);
    fputc('\n', out);
    ok = !ferror(out);
done:
    json_free(&j);
    json_free(&d);
    free(raw); free(layout); free(name); free(bin); free(path); free(src);
    return ok;
}

int cfpkg_cmd_import_swiftpm(int argc, char **argv) {
    int print = 0;
    char *dir = NULL;
    const char *usage = "Usage: cfpkg import-swiftpm [--dry-run|--print] [directory|Package.swift]\n"
                        "Evaluate a trusted local SwiftPM manifest and create cfabric.toml.\n";
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            fputs(usage, stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--dry-run") || !strcmp(argv[i], "--print")) print = 1;
        else if (!dir && argv[i][0] != '-') dir = argv[i];
        else { fputs(usage, stderr); return 2; }
    }
    if (!dir || !strcmp(dir, "Package.swift")) dir = ".";
    char *slash = strrchr(dir, '/');
    if (slash && !strcmp(slash, "/Package.swift")) {
        if (slash == dir) dir = "/";
        else *slash = 0;
    }
    char dest[CFPKG_PATH_MAX];
    if (snprintf(dest, sizeof(dest), "%s/cfabric.toml", dir) >= (int)sizeof(dest)) {
        fprintf(stderr, "cfpkg: package path too long\n");
        return 1;
    }
    if (!print && cfpkg_path_exists(dest)) {
        fprintf(stderr, "cfpkg: %s already exists (use --print to preview)\n", dest);
        return 1;
    }
    char *text = NULL;
    size_t len = 0;
    FILE *stream = open_memstream(&text, &len);
    if (!stream) { perror("cfpkg"); return 1; }
    int ok = convert(stream, dir);
    if (fclose(stream) || !ok) { free(text); return 1; }
    CfPkgManifest *manifest = NULL;
    CfPkgManifestError error;
    if (cfpkg_manifest_parse(text, len, &manifest, &error)) {
        fprintf(stderr, "cfpkg: %s\n", error.message);
        free(text);
        return 1;
    }
    cfpkg_manifest_free(manifest);
    FILE *out = print ? stdout : fopen(dest, "wx");
    if (!out) { perror(dest); free(text); return 1; }
    ok = fwrite(text, 1, len, out) == len;
    if (!print && fclose(out)) ok = 0;
    free(text);
    if (!ok) { perror("cfpkg: writing manifest"); return 1; }
    return 0;
}
