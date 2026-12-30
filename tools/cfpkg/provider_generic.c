/* Native and cross-target compiler frontends without a package-specific IR
 * graph. Delegate actual language/target checks to CFabric. */
#ifdef __APPLE__
#include <unistd.h>
#endif
#include "provider.h"
#include "manifest.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int validate(const CfPkgManifest *manifest, int test_mode, char *error, size_t size) {
    (void)manifest; (void)test_mode; (void)error; (void)size;
    return 0;
}

static size_t append_check_flags(char **argv, size_t argc,
                                 const CfPkgBuildRequest *request,
                                 char *max_errors_buf,
                                 size_t max_errors_buf_size) {
    if (request->check_stop_after && request->check_stop_after[0]) {
        argv[argc++] = (char *)"--stop-after";
        argv[argc++] = (char *)request->check_stop_after;
    }
    if (request->diag_format && request->diag_format[0]) {
        argv[argc++] = (char *)"--diag-format";
        argv[argc++] = (char *)request->diag_format;
    }
    if (request->filter_file && request->filter_file[0]) {
        argv[argc++] = (char *)"--filter-file";
        argv[argc++] = (char *)request->filter_file;
    }
    if (request->filter_unit && request->filter_unit[0]) {
        argv[argc++] = (char *)"--filter-unit";
        argv[argc++] = (char *)request->filter_unit;
    }
    if (request->filter_symbol && request->filter_symbol[0]) {
        argv[argc++] = (char *)"--filter-symbol";
        argv[argc++] = (char *)request->filter_symbol;
    }
    if (request->max_errors > 1 && max_errors_buf && max_errors_buf_size) {
        snprintf(max_errors_buf, max_errors_buf_size, "%d", request->max_errors);
        argv[argc++] = (char *)"--max-errors";
        argv[argc++] = max_errors_buf;
    }
    if (request->recover_check) argv[argc++] = (char *)"--recover-check";
    return argc;
}

static int build(const CfPkgBuildRequest *r, char *error, size_t size) {
    const char *lang = r->manifest->language;
    const char *backend = r->target && r->target->backend ? r->target->backend : "native";
    const CfPkgPackageGraph *graph = r->graph;
    size_t nodes = graph ? graph->node_count : 0;
    int library = r->build_kind && !strcmp(r->build_kind, "lib");
    const CfPkgBinary *bin = NULL;
    if (!library && r->build_name) {
        for (size_t i = 0; i < r->manifest->bin_count; i++)
            if (!strcmp(r->manifest->bins[i].name, r->build_name))
                bin = &r->manifest->bins[i];
    }
    size_t extra = bin ? bin->extra_source_count : 0;
    int multi = nodes > 1 || (extra && !strcmp(lang, "c"));
    if (r->test_mode || r->env_count || r->extra_cfg_count || r->feature_count) {
        snprintf(error, size, "%s does not support the Rust/Python test, feature or build-script protocol", lang);
        return 1;
    }
    int objc = !strcmp(lang, "objc");
    for (size_t i = 0; i < nodes; i++)
        if (!strcmp(graph->nodes[i].language, "objc")) objc = 1;
    /* Objective-C needs the hosted driver, including for source-only packages. */
    if (!strcmp(lang, "c")) for (size_t i = 0; i < extra; i++) {
        const char *ext = strrchr(bin->extra_sources[i], '.');
        if (ext && (!strcmp(ext, ".objc") || !strcmp(ext, ".m"))) objc = 1;
    }
    if (multi && objc) {
        if (library || strcmp(backend, "native") ||
            (strcmp(lang, "objc") && strcmp(lang, "c") && strcmp(lang, "swift"))) {
            snprintf(error, size, "Objective-C dependencies require a native C, Swift or Objective-C executable");
            return 1;
        }
        for (size_t i = 0; i < nodes; i++) {
            const char *dep = graph->nodes[i].language;
            if (strcmp(lang, "c") && i != graph->root_index && strcmp(dep, "c") && strcmp(dep, "objc")) {
                snprintf(error, size, "unsupported Objective-C dependency language '%s'", dep);
                return 1;
            }
        }
    } else if (multi) {
        if (library || strcmp(backend, "native") || (strcmp(lang, "c") && strcmp(lang, "ts"))) {
            snprintf(error, size, "multi-package linking requires a native C or TypeScript executable, got %s/%s", lang, backend);
            return 1;
        }
        for (size_t i = 0; i < nodes; i++) {
            /* The self-contained C link dispatches each dependency by suffix. */
            if (i == graph->root_index || !strcmp(lang, "c")) continue;
            if (strcmp(graph->nodes[i].language, "c") && strcmp(graph->nodes[i].language, "python")) {
                snprintf(error, size, "cannot link dependency '%s' (%s) with %s yet", graph->nodes[i].package_name, graph->nodes[i].language, lang);
                return 1;
            }
        }
    }
    size_t pf = r->profile ? r->profile->flag_count : 0, tf = r->target ? r->target->flag_count : 0;
    char **argv = calloc(48 + pf + tf + nodes + extra, sizeof(*argv));
    if (!argv) { snprintf(error, size, "out of memory"); return 1; }
    char flag[48];
    snprintf(flag, sizeof(flag), "--lang=%s", lang);
    size_t n = 0;
    argv[n++] = (char *)r->cfabric_path;
    /* For multiple TUs the compiler must infer each input's own language. */
    if (!multi) argv[n++] = flag;
    if (multi && !objc && (!strcmp(lang, "c") || r->check_only)) argv[n++] = "--link";
    for (size_t i = 0; i < pf; i++) argv[n++] = r->profile->flags[i];
    for (size_t i = 0; i < tf; i++) argv[n++] = r->target->flags[i];
    char max_errors_arg[32];
    max_errors_arg[0] = '\0';
    n = append_check_flags(argv, n, r, max_errors_arg, sizeof(max_errors_arg));
#ifdef __APPLE__
    /* Check cross-language symbols with a real link in a private directory. */
    char dir[] = "/tmp/cfpkg-check.XXXXXX", binary[sizeof(dir) + 8];
    int check_link = multi && objc && r->check_only;
    if (check_link) {
        if (!mkdtemp(dir)) {
            free(argv);
            snprintf(error, size, "cannot create temporary link directory");
            return 1;
        }
        snprintf(binary, sizeof(binary), "%s/check", dir);
        argv[n++] = "-o";
        argv[n++] = binary;
    } else
#endif
    int check_frontend_only = r->check_only && !multi &&
        (!strcmp(lang, "c") || !strcmp(lang, "cpp"));
    if (check_frontend_only) argv[n++] = "--check-only";
    else if (r->check_only) argv[n++] = "--emit-only";
    else {
        if (library) argv[n++] = "-c";
        else if (!strcmp(backend, "wasm")) argv[n++] = "--wasm";
        else if (!strcmp(backend, "verilog")) argv[n++] = "--verilog";
        argv[n++] = "-o";
        argv[n++] = (char *)r->output_path;
    }
    argv[n++] = (char *)r->build_path;
    for (size_t i = 0; i < extra; i++) argv[n++] = bin->extra_sources[i];
    char **objects = calloc(nodes ? nodes : 1, sizeof(*objects));
    if (!objects) {
#ifdef __APPLE__
        if (check_link) rmdir(dir);
#endif
        free(argv); snprintf(error,size,"out of memory"); return 1;
    }
    int rc = 0;
    if (multi) for (size_t i = 0; i < nodes; i++) {
        if (i == graph->root_index) continue;
        const CfPkgPackageNode *dep = &graph->nodes[i];
        if (!r->check_only && !strcmp(lang, "ts") && !strcmp(dep->language, "python")) {
            /* The hosted linker accepts ELF/Mach-O objects, not Python text.
             * Compile explicit Python native-library exports in their own TU. */
            char dir[CFPKG_PATH_MAX];
            if (snprintf(dir,sizeof(dir),"%s/cfg",r->target_dir) >= (int)sizeof(dir) ||
                cfpkg_mkdir_p(dir,error,size) != 0) { rc=1; break; }
            objects[i]=malloc(CFPKG_PATH_MAX);
            char **compile=calloc(8+pf+tf,sizeof(*compile));
            if (!objects[i] || !compile ||
                snprintf(objects[i],CFPKG_PATH_MAX,"%s/polyglot-%zu.o",dir,i)>=CFPKG_PATH_MAX) {
                free(compile);snprintf(error,size,"native object path allocation failed");rc=1;break;
            }
            size_t k=0;
            compile[k++]=(char *)r->cfabric_path;compile[k++]="--lang=python";
            for(size_t j=0;j<pf;j++)compile[k++]=r->profile->flags[j];
            for(size_t j=0;j<tf;j++)compile[k++]=r->target->flags[j];
            compile[k++]="-c";compile[k++]="-o";compile[k++]=objects[i];compile[k++]=(char *)dep->source_path;
            remove(objects[i]);
            rc=cfpkg_run_process(compile);free(compile);
            if(rc||!cfpkg_is_regular_file(objects[i])) {if(!rc)rc=1;break;}
            argv[n++]=objects[i];
        } else argv[n++]=(char *)dep->source_path;
    }
    if(!rc)rc=cfpkg_run_process(argv);
    for(size_t i=0;i<nodes;i++)free(objects[i]);
    free(objects);free(argv);
#ifdef __APPLE__
    if (check_link) { remove(binary); rmdir(dir); }
#endif
    if (rc < 0) { snprintf(error, size, "failed to start cfabric"); return 1; }
    if (rc) return rc;
    if (!r->check_only && !cfpkg_is_regular_file(r->output_path)) {
        snprintf(error, size, "compiler did not produce the requested %s artifact (this frontend may be direct-run only)", lang);
        return 1;
    }
    return 0;
}

static const CfPkgProvider providers[] = {
#define CFPKG_LANG(name, ext, a, b, c, d, bin, lib) \
    { .language=name, .description="CFabric " name " frontend", .source_ext=ext, \
      .default_bin_path="src/main" ext, .default_lib_path="src/lib" ext, .default_bin_dir="src/bin", \
      .bin_template=bin, .lib_template=lib, .native_lib_object=1, .validate=validate, .build=build },
#include "languages.def"
#undef CFPKG_LANG
};

void cfpkg_register_generic_providers(void) {
    for (size_t i = 0; i < sizeof(providers)/sizeof(*providers); i++)
        if (!cfpkg_provider_find(providers[i].language)) cfpkg_provider_register(&providers[i]);
}
