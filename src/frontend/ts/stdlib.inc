/* Standard modules use ordinary file bindings. Aliases and re-exports
 * retain the lowering callback, and only calls introduce runtime references. */
static TsValue node_member(TsParser *p, const char *module, const char *method, int line) {
    TsValue path = ascii_literal(p, cf_str_cstr(module));
    TsValue ns = call_builtin(p, CF_STR_LIT("__cf_ts_node_namespace"), TS_TYPE_ANY, &path, 1);
    TsValue member = get_property(p, ns, ascii_literal(p, cf_str_cstr(method)), line);
    release_value(p, ns);
    return member;
}

#include "node_buffer.inc"
#include "node_crypto.inc"
#include "node_fs.inc"
#include "node_path.inc"
#include "node_url.inc"
#include "node_os.inc"
#include "node_child_process.inc"
#include "node_util.inc"
#include "node_events.inc"
#include "node_process.inc"

typedef struct {
    const char *name, *alias;
    const char *const *methods;
    uint32_t count;
    TsBuiltinCall lower;
} TsBuiltinModule;

static const char *const readline_methods[] = {"createInterface"};
static TsValue parse_readline_call(TsParser *p, uint32_t method, int line) {
    return node_member(p, "node:readline", readline_methods[method], line);
}

static const char *const stream_methods[] = {"Readable"};

static TsValue parse_stream_call(TsParser *p, uint32_t method, int line) {
    return node_member(p, "node:stream", stream_methods[method], line);
}

static const TsBuiltinModule stdlib_modules[] = {
    {"node:readline", "readline", readline_methods, 1, parse_readline_call},
    {"node:stream", "stream", stream_methods, 1, parse_stream_call},
    {"node:fs/promises", "fs/promises", fsp_methods, sizeof(fsp_methods) / sizeof(*fsp_methods), parse_fsp_call},
    {"node:events", "events", event_exports, 1, parse_event_call},
    {"node:crypto", "crypto", crypto_methods, sizeof(crypto_methods) / sizeof(*crypto_methods), parse_crypto_call},
    {"node:util", "util", util_methods, sizeof(util_methods) / sizeof(*util_methods), parse_util_call},
    {"node:buffer", "buffer", buffer_exports, sizeof(buffer_exports) / sizeof(*buffer_exports), parse_buffer_export},
    {"node:child_process", "child_process", child_methods,
     sizeof(child_methods) / sizeof(*child_methods), parse_child_call},
    {"node:os", "os", os_methods, sizeof(os_methods) / sizeof(*os_methods), parse_os_call},
    {"node:url", "url", url_methods, sizeof(url_methods) / sizeof(*url_methods), parse_url_call},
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
        if (file_count == TS_MAX_FILES) ts_die(line, "too many imported files");
        uint32_t parent = p->file, id = file_count++;
        files[id] = (TsFile){.path = module->name};
        p->file = id;
        if (module->lower == parse_event_call) register_event_class(p, line);
        else bind_name(p, (TsToken){CF_STR_LIT("default"), TS_DEFAULT, line}, TS_NAMESPACE, id, true);
        if (module->lower == parse_fs_call) register_dirent_class(p, line);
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
