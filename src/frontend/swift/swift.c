#include "swift_internal.h"

/* The recovery probe needs to distinguish errors at revisited source
 * locations. Reporting a phase never changes the compilation path. */
static void sw_trace_phase(const char *phase) {
    if (getenv("CFABRIC_SWIFT_TRACE_PHASES"))
        fprintf(stderr, "swift-phase: %s\n", phase);
}

static void sw_foundation_field_types(SwiftParser *p, const char *source) {
    /* AUDIT[RED] SWIFT-11 (source): raw strstr(source) scans comments/strings to inject Foundation types */
    int need_resources = cf_target_darwin() && (strstr(source, "URLResourceKey") ||
        strstr(source, "URLResourceValues") || strstr(source, "resourceValues") ||
        strstr(source, "includingPropertiesForKeys"));
    if (need_resources && !sw_enum_find(p, "URLResourceKey") && !sw_struct_find(p, "URLResourceValues")) {
        SwLexer saved = p->lex;
        p->lex = (SwLexer){.line = 1, .src =
            "enum URLResourceKey: String, Hashable { "
            "case isRegularFileKey = \"NSURLIsRegularFileKey\" "
            "case isSymbolicLinkKey = \"NSURLIsSymbolicLinkKey\" "
            "case isDirectoryKey = \"NSURLIsDirectoryKey\" "
            "case fileSizeKey = \"NSURLFileSizeKey\" "
            "case fileAllocatedSizeKey = \"NSURLFileAllocatedSizeKey\" "
            "case totalFileAllocatedSizeKey = \"NSURLTotalFileAllocatedSizeKey\" } "
            "struct URLResourceValues { var isRegularFile: Bool?; var isSymbolicLink: Bool?; "
            "var isDirectory: Bool?; var fileSize: Int?; var fileAllocatedSize: Int?; var totalFileAllocatedSize: Int? }"};
        sw_next(&p->lex);
        sw_enum_def(p);
        sw_struct_def(p);
        p->resource_key_type = sw_named_type(p, "URLResourceKey");
        p->lex = saved;
    }
    int checking = strstr(source, "NSRegularExpression") || strstr(source, "NSTextCheckingResult");
    if ((checking || strstr(source, "NSRange")) && !sw_struct_find(p, "NSRange")) {
        SwLexer saved = p->lex;
        p->lex = (SwLexer){.line = 1, .src = "struct NSRange: Equatable { var location: Int; var length: Int }"};
        sw_next(&p->lex);
        sw_struct_def(p);
        if (checking && !sw_struct_find(p, "NSTextCheckingResult")) {
            p->lex = (SwLexer){.line = 1, .src = "struct NSTextCheckingResult { let ranges: [NSRange] }"};
            sw_next(&p->lex);
            sw_struct_def(p);
            p->checking_result = p->structs[p->struct_count - 1].type_id;
        }
        p->lex = saved;
    }
}

void sw_compile_unit(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    /* The fixed tables are hundreds of MiB. Allocate them lazily on the heap
     * so they stay out of static .bss (keeping PC-relative relocations within
     * range on RISC-V 64) and small programs touch only the pages they use. */
    static SwiftParser *pp;
    static SwStruct *structs;
    static SwEnum *enums;
    static SwProtocol *protocols;
    static SwClass *classes;
    static SwActor *actors;
    static SwInitializer *initializers;
    if (!pp) {
        pp = calloc(1, sizeof(*pp));
        structs = calloc(SW_MAX_STRUCTS, sizeof(*structs));
        enums = calloc(SW_MAX_ENUMS, sizeof(*enums));
        protocols = calloc(SW_MAX_PROTOCOLS, sizeof(*protocols));
        classes = calloc(SW_MAX_CLASSES, sizeof(*classes));
        actors = calloc(SW_MAX_ACTORS, sizeof(*actors));
        initializers = calloc(SW_MAX_STRUCTS, sizeof(*initializers));
        if (!pp || !structs || !enums || !protocols || !classes || !actors || !initializers)
            sw_die(0, "out of memory allocating Swift compiler state");
    }
    SwiftParser *p_ptr = pp;
    #define p (*p_ptr)
    for (int i = 0; i < p.protocol_count; i++) free(p.protocols[i].methods);
    for (int i = 0; i < p.class_count; i++) {
        free(classes[i].methods);
        free(classes[i].method_labels);
    }
    memset(&p, 0, sizeof(p));
    p.structs = structs;
    p.enums = enums;
    p.protocols = protocols;
    p.classes = classes;
    p.actors = actors;
    p.initializers = initializers;
    p.generic_decl = -1;
    p.gen_active_generic = -1;
    p.generic_type_decl = -1;
    p.type_gen_active = -1;
    p.protocol_decl = -1;
    for (int i = 0; i < CF_RT_CAP_COUNT; i++) p.cap_cores[i] = -1;
    p.collecting_declarations = 1;
    p.lex.src = source;
    p.string_limit = SW_MAX_STRING;
    p.lex.string_limit = &p.string_limit;
    /* Keep ASCII-only programs on the existing constant-time count path. */
    for (const unsigned char *s = (const unsigned char *)source; *s; s++) {
        if (*s >= 128 || (*s == 92 && s[1] == 'u')) {
            p.has_utf8 = 1;
            break;
        }
    }
    p.lex.pos = 0;
    p.lex.line = 1;
    p.path = path;
    cf_micro_diag_set_source("swift", path, source);
    SwSkip skips[256];
    sw_trace_phase("declarations");
    sw_conditions(&p.lex, skips, sizeof(skips) / sizeof(*skips));
    const SwSkip *conditions = p.lex.skips;
    p.lex.uses_uniqueness = &p.track_uniqueness;
    sw_next(&p.lex);

    cf_native_batches_reset();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;

    /* Types 0 and 1 are Int and Bool. */
    p.types[SW_TYPE_INT] = (SwType){SW_T_INT, 0, 0};
    p.types[SW_TYPE_BOOL] = (SwType){SW_T_BOOL, 0, 0};
    p.types[SW_TYPE_STRING] = (SwType){SW_T_STRING, 0, 0};
    p.types[SW_TYPE_DOUBLE] = (SwType){SW_T_DOUBLE, 0, 0};
    p.types[SW_TYPE_FLOAT] = (SwType){SW_T_FLOAT, 0, 0};
    p.type_count = 5;

    p.main_core = g_cf.core_count++;
    IPCore *main = &g_cf.cores[p.main_core];
    cf_reset_core(main);
    strcpy(main->name, "main");
    main->is_defined = true;
    main->ret_type = (CType){.base = TY_I32};
    g_cf.main_core_id = (int32_t)p.main_core;

    /* Pass 1: collect type definitions and function signatures (allocating
     * core ids) without emitting code, so calls can refer forward/mutually. */
    int foundation_fields = 0;
    while (p.lex.t.kind != SW_EOF) {
        if (!foundation_fields && p.imports_foundation) {
            foundation_fields = 1;
            sw_foundation_field_types(&p, source);
        }
        if (sw_native_decl(&p, 1)) continue;
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "enum")) {
            sw_enum_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "struct")) {
            sw_struct_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "protocol")) {
            sw_protocol_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "extension")) {
            sw_extension_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "actor")) {
            sw_actor_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "class")) {
            sw_class_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "func")) {
            sw_declare_function(&p, NULL);
            continue;
        }
        sw_next(&p.lex);
    }

#if defined(__APPLE__)
    if ((p.imports_foundation || p.imports_darwin) && cf_target_darwin() && (strstr(source, "ifaddrs") || strstr(source, "sockaddr")) &&
        !sw_struct_find(&p, "ifaddrs") && !sw_struct_find(&p, "sockaddr") &&
        !sw_struct_find(&p, "sockaddr_in") && !sw_struct_find(&p, "in_addr")) {
        SwLexer saved = p.lex;
        p.lex = (SwLexer){.line = 1, .src =
            "struct sockaddr { var sa_family: UInt8 } "
            "struct in_addr { var s_addr: UInt32 } "
            "struct sockaddr_in { var sin_addr: in_addr } "
            "struct ifaddrs { var ifa_next: UnsafeMutablePointer<ifaddrs>?; "
            "var ifa_name: UnsafeMutablePointer<UInt8>?; var ifa_flags: UInt32; "
            "var ifa_addr: UnsafeMutablePointer<sockaddr>?; var ifa_netmask: UnsafeMutablePointer<sockaddr>? }"};
        sw_next(&p.lex);
        int *ids[] = {&p.sockaddr_type, &p.in_addr_type, &p.sockaddr_in_type, &p.ifaddrs_type};
        for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
            sw_struct_def(&p);
            *ids[i] = p.structs[p.struct_count - 1].type_id;
        }
        p.lex = saved;
    }
#endif
    if (cf_target_darwin() && (p.imports_foundation || p.imports_darwin) &&
        strstr(source, "winsize") && !sw_struct_find(&p, "winsize")) {
        SwLexer saved = p.lex;
        p.lex = (SwLexer){.line = 1, .src =
            "struct winsize { var ws_row: UInt16 = 0; var ws_col: UInt16 = 0; "
            "var ws_xpixel: UInt16 = 0; var ws_ypixel: UInt16 = 0 }"};
        sw_next(&p.lex);
        sw_struct_def(&p);
        p.lex = saved;
    }
    if ((p.imports_foundation || p.imports_darwin) && strstr(source, "lstat") && !sw_struct_find(&p, "stat")) {
        SwLexer saved = p.lex;
        p.lex = (SwLexer){.line = 1, .src =
            "struct stat { var st_dev: Int32; var st_ino: UInt64; var st_nlink: Int; "
            "var st_blocks: Int64; var st_size: Int64 }"};
        sw_next(&p.lex);
        sw_struct_def(&p);
        p.stat_type = p.structs[p.struct_count - 1].type_id;
        p.lex = saved;
    }
    if (p.imports_foundation && strstr(source, "attributesOfItem")) {
        p.has_deinit = 1;
        if (strstr(source, "FileAttributeType") && !sw_enum_find(&p, "FileAttributeType")) {
            SwLexer saved = p.lex;
            p.lex = (SwLexer){.line = 1, .src =
                "enum FileAttributeType: String { "
                "case typeDirectory = \"NSFileTypeDirectory\" "
                "case typeRegular = \"NSFileTypeRegular\" "
                "case typeSymbolicLink = \"NSFileTypeSymbolicLink\" "
                "case typeSocket = \"NSFileTypeSocket\" "
                "case typeCharacterSpecial = \"NSFileTypeCharacterSpecial\" "
                "case typeBlockSpecial = \"NSFileTypeBlockSpecial\" "
                "case typeUnknown = \"NSFileTypeUnknown\" }"};
            sw_next(&p.lex);
            sw_enum_def(&p);
            p.lex = saved;
        }
    }
    if (p.imports_foundation && strstr(source, "DecodingError") &&
        !sw_enum_find(&p, "DecodingError") && !sw_struct_find(&p, "DecodingError")) {
        SwLexer saved = p.lex;
        p.lex = (SwLexer){.line = 1, .src =
            "enum DecodingError: Error { "
            "struct Key { let stringValue: String } "
            "struct Context { let codingPath: [Key]; let debugDescription: String } "
            "case keyNotFound(Key, Context) "
            "case typeMismatch(Any.Type, Context) "
            "case valueNotFound(Any.Type, Context) "
            "case dataCorrupted(Context) }"};
        sw_next(&p.lex);
        sw_enum_def(&p);
        p.decoding_error = p.enums[p.enum_count - 1].type_id;
        p.lex = saved;
    }
    /* Extensions in later files may supply the target of a nested typealias. */
    for (int i = 0; i < p.struct_count; i++) {
        SwStruct *sd = &p.structs[i];
        for (int j = 0; j < sd->naliases; j++)
            if (sd->deferred_aliases[j].line)
                sd->alias_types[j] = sw_resolve_stored_type(&p, &sd->deferred_aliases[j]);
    }
    for (int i = 0; i < p.gen_type_count; i++)
        sw_resolve_generic_fields(&p, &p.gen_types[i]);
    SwLexer end = p.lex;
    for (int i = 0; i < p.module_alias_count; i++) {
        if (p.module_alias_types[i] >= 0) continue;
        if (p.module_alias_bare[i] && sw_gen_type_find(&p, p.module_alias_names[i])) continue;
        p.lex = p.module_alias_rhs[i];
        p.module_alias_types[i] = sw_parse_type(&p);
    }
    p.lex = end;
    sw_trace_phase("extensions");
    sw_collect_extensions(&p);
    /* Native Foundation references can also originate inside method bodies.
     * Enable their cleanup scopes before the first body is emitted. */
    p.json_formatting = p.imports_foundation && strstr(source, "outputFormatting");
    p.json_user_info = p.imports_foundation && strstr(source, "userInfo") && strstr(source, "CodingUserInfoKey");
    p.json_custom_dates = p.imports_foundation && strstr(source, "dateDecodingStrategy");
    p.json_date_strategy = p.imports_foundation && strstr(source, "dateEncodingStrategy");
    if (p.imports_foundation && (strstr(source, "Locale") || strstr(source, "DateFormatter") || strstr(source, "Calendar") || strstr(source, "NSRegularExpression") || strstr(source, "NSMutableString") || strstr(source, "enumerator") || strstr(source, "URLComponents") || strstr(source, "URLSession") || strstr(source, "URLRequest") || strstr(source, "URLResponse") || strstr(source, "FileHandle") || strstr(source, "Process") || strstr(source, "Pipe") || strstr(source, "Dispatch"))) p.has_deinit = 1;
    /* Uniqueness queries need counts even for classes without deinitializers. */
    if (p.imports_notifications || p.imports_corevideo || p.imports_coretext) p.has_deinit = 1;
    p.readability_used = p.imports_foundation && cf_target_darwin() && strstr(source, "readabilityHandler");
    p.weak_captures |= p.readability_used && strstr(source, "weak");
    if (p.track_uniqueness && !sw_func(&p, "isKnownUniquelyReferenced")) p.has_deinit = 1;
    else p.track_uniqueness = 0;
    if (p.weak_captures) p.has_deinit = p.track_uniqueness = 1;
    sw_trace_phase("fields");
    sw_resolve_reference_fields(&p);
    for (int i = 0; i < p.protocol_count; i++) {
        SwProtocol *pr = &p.protocols[i];
        if (pr->unresolved_line)
            sw_die(pr->unresolved_line, "unknown protocol '%s'", pr->name);
    }
    p.collecting_declarations = 0;
    sw_trace_phase("signatures");
    sw_resolve_generic_functions(&p);
    sw_resolve_protocols(&p);
    for (int i = 0; i < p.protocol_count; i++) {
        SwProtocol *pr = &p.protocols[i];
        if (pr->existential_line && pr->nassocs)
            sw_die(pr->existential_line, "protocol '%s' has associated types and cannot be used as an existential type", pr->name);
    }
    sw_trace_phase("conformances");
    sw_validate_all_conformers(&p);
    sw_declare_array_extensions(&p);
    /* Constant predicates share one implementation per result. */
    for (int truth = 0; truth < 2; truth++) {
        if (!p.predicate_core[truth]) continue;
        IPCore *core = &g_cf.cores[p.predicate_core[truth]];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), "__swift_predicate_%d", truth);
        core->is_defined = core->is_static = true;
        core->ret_type = (CType){.base = TY_I64};
        core->start_node = g_cf.node_count;
        sw_node(OP_RET, 0, 0, sw_const(truth), WIRE_NONE, WIRE_NONE, 0);
        core->end_node = g_cf.node_count;
        sw_batch_boundary();
    }
    sw_trace_phase("actors");
    sw_actor_discover_instances(&p);
    /* A library can receive an actor without constructing it at top level.
     * Finish discovering those receivers before fixing the dispatch table. */
    int defer_dispatch = p.actor_count && !sw_actor_total_instances(&p);
    for (int i = 0; i < p.generic_count; i++)
        if (p.generics[i].owner_kind == SW_GENERIC_ACTOR) defer_dispatch = 1;
    if (sw_actor_total_instances(&p) > 0) {
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_INIT);
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_SEND);
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_RECV);
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_READY);
        if (!defer_dispatch) {
            sw_actor_dispatch_begin(&p);
            sw_actor_dispatch_generate(&p);
            sw_actor_dispatch_end(&p);
        }
    }

    sw_trace_phase("bodies");
    /* Pass 2a: emit every function body first, so each function core owns a
     * contiguous node range and forward top-level calls are valid. */
    p.lex.pos = 0;
    p.lex.line = 1;
    memset(&p.lex.t, 0, sizeof(p.lex.t));
    sw_next(&p.lex);
    p.var_count = 0;
    p.break_depth = 0;
    p.in_top_level = 0;
    while (p.lex.t.kind != SW_EOF) {
        if (sw_native_decl(&p, 0)) continue;
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "enum")) {
            if (sw_current_def_is_generic_type(&p)) {
                sw_skip_definition(&p);
                continue;
            }
            sw_enum_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "struct")) {
            if (sw_current_def_is_generic_type(&p)) {
                sw_skip_definition(&p);
                continue;
            }
            sw_struct_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "protocol")) {
            sw_skip_definition(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "extension")) {
            sw_extension_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "actor")) {
            sw_skip_definition(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "class")) {
            if (sw_current_def_is_generic_type(&p)) {
                sw_skip_definition(&p);
                continue;
            }
            sw_class_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "func")) {
            sw_function(&p, NULL);
            continue;
        }
        sw_next(&p.lex);
    }

    /* Actor declarations are skipped in pass 2a. */
    for (int i = 0; i < p.actor_count; i++)
        sw_emit_actor_members(&p, &p.actors[i]);
    p.type_scope = 0;

    sw_trace_phase("top-level");
    /* Pass 2b: emit top-level statements into the main core, skipping all
     * definitions. */
    p.lex.pos = 0;
    p.lex.line = 1;
    memset(&p.lex.t, 0, sizeof(p.lex.t));
    sw_next(&p.lex);
    p.var_count = 0;
    p.ninout_count = 0;
    p.break_depth = 0;
    int main_started = 0;
    p.core = main;
    p.cur_ret_type = 0;
    p.in_top_level = 1;
    if (sw_actor_total_instances(&p) > 0) {
        main->start_node = g_cf.node_count;
        main_started = 1;
        sw_actor_main_begin(&p);
    }
    while (p.lex.t.kind != SW_EOF) {
        if (sw_native_decl(&p, 0)) continue;
        if (p.lex.t.kind == SW_ID &&
            (!strcmp(p.lex.t.text, "enum") || !strcmp(p.lex.t.text, "struct") ||
             !strcmp(p.lex.t.text, "func") || !strcmp(p.lex.t.text, "class") ||
             !strcmp(p.lex.t.text, "protocol") || !strcmp(p.lex.t.text, "actor") ||
             !strcmp(p.lex.t.text, "extension"))) {
            sw_skip_definition(&p);
            continue;
        }
        if (p.entry_line) sw_die(p.lex.t.line, "top-level code conflicts with @main");
        if (!main_started) {
            main->start_node = g_cf.node_count;
            main_started = 1;
        }
        p.core = main;
        p.cur_ret_type = 0;
        sw_stmt(&p);
    }
    p.core = main;
    if (!main_started) main->start_node = g_cf.node_count;
    if (p.entry_line) {
        SwFunc *entry = NULL;
        for (unsigned i = 0; i < p.func_count; i++) {
            if (!strcmp(p.funcs[i].name, p.entry_name) && !p.funcs[i].nparams)
                entry = &p.funcs[i];
        }
        if (!entry || entry->has_result)
            sw_die(p.entry_line, "@main requires a static func main() with no result");
        /* Use the same inline await and error propagation as top-level code. */
        p.awaiting = 1;
        p.try_mode = 3;
        sw_call(&p, entry, NULL, 0, p.entry_line);
        p.awaiting = p.try_mode = 0;
    }
    if (sw_actor_total_instances(&p) > 0) {
        sw_actor_main_end(&p);
    }
    p.in_top_level = 0;
    uint16_t zero = sw_const(0);
    p.core = main;
    sw_node(OP_RET, 0, 0, zero, WIRE_NONE, WIRE_NONE, 0);
    main->end_node = g_cf.node_count;
    sw_batch_boundary();

    /* Actor calls in main determine which generic handlers are needed.
     * The dispatcher core ID was reserved when the actor was declared. */
    if (defer_dispatch && sw_actor_total_instances(&p) > 0) {
        sw_actor_dispatch_begin(&p);
        sw_actor_dispatch_generate(&p);
        sw_actor_dispatch_end(&p);
    }

    sw_trace_phase("specializations");
    /* S8a/S8b/S8c: emit requested generic instances and generic-type instance
     * methods. Emitting a body can request more instances/types, so iterate
     * until no new work remains. */
    int progress;
    do {
        progress = sw_emit_default_closures(&p);
        progress |= sw_emit_scalar_actors(&p);
        progress |= sw_emit_generic_type_pending(&p);
        progress |= sw_emit_protocol_statics(&p);
        for (int i = 0; i < p.gen_inst_count; i++) {
            if (p.gen_inst_emitted[i]) continue;
            p.gen_inst_emitted[i] = 1;
            sw_emit_generic_instance(&p, i);
            progress = 1;
        }
    } while (progress);
    sw_validate_all_conformers(&p);
    sw_check_callback_defaults(&p);
    sw_emit_pending_noops(&p);
    sw_emit_method_thunks(&p);
    sw_emit_json_decoders(&p);
    sw_emit_equalities(&p);
    sw_emit_json_encoders(&p);
    sw_emit_array_refs(&p);
    sw_emit_task_key(&p);
    sw_emit_url_callbacks(&p);
    sw_emit_completion_callbacks(&p);
    sw_emit_cap_bodies(&p);

    sw_trace_phase("codegen");
    int64_t parsed = cf_now_ns();
    cf_native_batches_emit(start, parsed);
    if (conditions != skips) free((void *)conditions);
}
