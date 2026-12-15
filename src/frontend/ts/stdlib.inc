/* Standard modules use ordinary file bindings. Aliases and re-exports
 * retain the lowering callback, and only calls introduce runtime references. */
#include "node_buffer.inc"
#include "node_crypto.inc"
#include "node_fs.inc"
#include "node_path.inc"
#include "node_os.inc"
#include "node_child_process.inc"

/* util.inherits changes the static class graph during module registration. */
static const char *const util_methods[] = {"inherits"};
static TsValue parse_util_call(TsParser *p, uint32_t method, int line) {
    (void)p;
    (void)method;
    cf_die(line, "TypeScript: util.inherits requires a static module-level call");
}

typedef struct {
    const char *name, *alias;
    const char *const *methods;
    uint32_t count;
    TsBuiltinCall lower;
} TsBuiltinModule;

static const TsBuiltinModule stdlib_modules[] = {
    {"node:crypto", "crypto", crypto_methods, sizeof(crypto_methods) / sizeof(*crypto_methods), parse_crypto_call},
    {"node:util", "util", util_methods, 1, parse_util_call},
    {"node:buffer", "buffer", buffer_exports, 1, parse_buffer_export},
    {"node:child_process", "child_process", child_methods,
     sizeof(child_methods) / sizeof(*child_methods), parse_child_call},
    {"node:os", "os", os_methods, sizeof(os_methods) / sizeof(*os_methods), parse_os_call},
    {"node:path", "path", path_methods, sizeof(path_methods) / sizeof(*path_methods), parse_path_call},
    {"node:fs", "fs", fs_methods, sizeof(fs_methods) / sizeof(*fs_methods), parse_fs_call},
};

static uint32_t load_builtin(TsParser *p, CfStr spec, int line) {
    if (cf_str_eq(spec, CF_STR_LIT("path/posix")) || cf_str_eq(spec, CF_STR_LIT("node:path/posix")))
        spec = CF_STR_LIT("node:path");
    for (size_t i = 0; i < sizeof(stdlib_modules) / sizeof(*stdlib_modules); i++) {
        const TsBuiltinModule *module = &stdlib_modules[i];
        if (!cf_str_eq(spec, cf_str_cstr(module->name)) &&
            !cf_str_eq(spec, cf_str_cstr(module->alias))) continue;
        for (uint32_t j = 1; j < file_count; j++)
            if (!strcmp(files[j].path, module->name)) return j;
        if (file_count == TS_MAX_FILES) cf_die(line, "TypeScript: too many imported files");
        uint32_t parent = p->file, id = file_count++;
        files[id] = (TsFile){.path = module->name};
        p->file = id;
        bind_name(p, (TsToken){CF_STR_LIT("default"), TS_DEFAULT, line}, TS_NAMESPACE, id, true);
        if (module->lower == parse_path_call)
            bind_name(p, (TsToken){CF_STR_LIT("posix"), TS_NAME, line}, TS_NAMESPACE, id, true);
        for (uint32_t j = 0; j < module->count; j++) {
            TsToken name = {cf_str_cstr(module->methods[j]), TS_NAME, line};
            bind_name(p, name, TS_BUILTIN, j, true)->lower = module->lower;
        }
        p->file = parent;
        return id;
    }
    return 0;
}
