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

static int matches(const Json *j, size_t obj, const char *key, const char *value) {
    char *s = json_string(j, json_get(j, obj, key));
    int ok = s && !strcmp(s, value);
    free(s);
    return ok;
}

static size_t find_target(const Json *j, const char *name) {
    size_t targets = json_get(j, 1, "targets"), found = 0;
    for (size_t t = json_first(j, targets); t; t = json_next(j, targets, t)) {
        if (!matches(j, t, "type", "executable") || (name && !matches(j, t, "name", name)))
            continue;
        if (found) return 0;
        found = t;
    }
    return found;
}

static int write_sources(FILE *out, const Json *d, size_t target, const char *bin) {
    size_t sources = json_get(d, target, "sources");
    size_t first = json_first(d, sources);
    char *path = json_string(d, json_get(d, target, "path"));
    if (!path || !first) {
        fprintf(stderr, "cfpkg: cannot resolve Swift sources for '%s'\n", bin);
        free(path);
        return 0;
    }
    fprintf(out, "\n[[bin]]\nname = \"%s\"\npath = ", bin);
    size_t count = 0;
    for (size_t i = first; i; i = json_next(d, sources, i)) {
        char *src = json_string(d, i);
        const char *ext = src ? strrchr(src, '.') : NULL;
        char file[CFPKG_PATH_MAX];
        int root = !strcmp(path, ".");
        if (!ext || strcmp(ext, ".swift") ||
            snprintf(file, sizeof(file), "%s%s%s", root ? "" : path, root ? "" : "/", src)
                >= (int)sizeof(file) || file[0] == '-') {
            fprintf(stderr, "cfpkg: unsupported source in Swift target '%s': %s\n", bin, src ? src : "");
            free(src);
            free(path);
            return 0;
        }
        free(src);
        if (count == 1) fputs("\nextra-sources = [", out);
        if (count) fputs("\n    ", out);
        json_quote(out, file);
        if (count) fputc(',', out);
        count++;
    }
    fputs(count > 1 ? "\n]\n" : "\n", out);
    free(path);
    return !ferror(out);
}

/* dump-package carries linker settings. describe resolves SwiftPM's source
 * layout, including custom target paths and exclusions. */
static int convert(FILE *out, char *dir, const char *selected, int partial) {
    char *dump[] = {"swift", "package", "--package-path", dir, "dump-package", NULL};
    char *describe[] = {"swift", "package", "--package-path", dir, "describe", "--type", "json", NULL};
    Json j = {0}, d = {0};
    char *raw = NULL, *layout = NULL, *name = NULL, *bin = NULL;
    int ok = 0;
    if (!read_swiftpm(&j, &raw, dump)) goto done;
    size_t target = find_target(&j, selected);
    if (!target) {
        fprintf(stderr, "cfpkg: expected one SwiftPM executable target (select with --target NAME)\n");
        goto done;
    }
    if (json_first(&j, json_get(&j, target, "resources")) ||
        json_first(&j, json_get(&j, target, "pluginUsages"))) {
        fprintf(stderr, "cfpkg: SwiftPM resources and plugins are unsupported\n");
        goto done;
    }
    int deps = json_first(&j, json_get(&j, target, "dependencies")) != 0;
    if (deps && !partial) {
        fprintf(stderr, "cfpkg: SwiftPM target dependencies are unsupported (use --sources-only to omit them)\n");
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
    size_t resolved = find_target(&d, bin);
    if (deps) {
        fprintf(stderr, "cfpkg: warning: omitting SwiftPM dependencies of '%s'\n", bin);
        fputs("# SwiftPM dependencies omitted by --sources-only\n", out);
        const char *keys[] = {"target_dependencies", "product_dependencies"};
        for (size_t k = 0; k < 2; k++) {
            size_t list = json_get(&d, resolved, keys[k]);
            for (size_t i = json_first(&d, list); i; i = json_next(&d, list, i)) {
                char *dep = json_string(&d, i);
                if (!dep) continue;
                fputs("#   ", out);
                json_quote(out, dep);
                fputc('\n', out);
                free(dep);
            }
        }
    }
    ok = write_sources(out, &d, resolved, bin);
done:
    json_free(&j);
    json_free(&d);
    free(raw); free(layout); free(name); free(bin);
    return ok;
}

int cfpkg_cmd_import_swiftpm(int argc, char **argv) {
    int print = 0, partial = 0;
    const char *selected = NULL;
    char *dir = NULL;
    const char *usage = "Usage: cfpkg import swiftpm [--dry-run|--print] [--target NAME] [--sources-only] [directory|Package.swift]\n"
                        "Evaluate a trusted local SwiftPM manifest and create cfpkg.toml.\n"
                        "  --target NAME   Select an executable target by name.\n"
                        "  --sources-only  Omit target dependencies and list them in comments.\n";
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            fputs(usage, stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--dry-run") || !strcmp(argv[i], "--print")) print = 1;
        else if (!strcmp(argv[i], "--sources-only")) partial = 1;
        else if (!strcmp(argv[i], "--target") && !selected && i + 1 < argc) selected = argv[++i];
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
    if (snprintf(dest, sizeof(dest), "%s/%s", dir, cfpkg_manifest_name(dir)) >= (int)sizeof(dest)) {
        fprintf(stderr, "cfpkg: package path too long\n");
        return 1;
    }
    if (!print && cfpkg_path_exists(dest)) {
        fprintf(stderr, "cfpkg: %s already exists (use --print to preview)\n", dest);
        return 1;
    }
    char *text = NULL;
    size_t len = 0;
#ifdef _WIN32
    /* No open_memstream in the UCRT: convert into a tmpfile, read back. */
    FILE *stream = tmpfile();
    if (!stream) { perror("cfpkg"); return 1; }
    int ok = convert(stream, dir, selected, partial);
    if (ok) {
        rewind(stream);
        size_t cap = 4096;
        text = (char *)malloc(cap);
        if (!text) ok = 0;
        while (ok) {
            if (len + 1024 + 1 > cap) {
                char *grown = (char *)realloc(text, cap * 2);
                if (!grown) { ok = 0; break; }
                text = grown;
                cap *= 2;
            }
            size_t got = fread(text + len, 1, cap - len - 1, stream);
            if (got == 0) break;
            len += got;
        }
        if (text) text[len] = '\0';
    }
    if (fclose(stream) || !ok) { free(text); return 1; }
#else
    FILE *stream = open_memstream(&text, &len);
    if (!stream) { perror("cfpkg"); return 1; }
    int ok = convert(stream, dir, selected, partial);
    if (fclose(stream) || !ok) { free(text); return 1; }
#endif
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
