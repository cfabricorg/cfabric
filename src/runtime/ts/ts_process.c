/* Native entry point, process arguments and the synchronous exit hook. */
int getgroups(int count, unsigned int *groups);
static CfTsAny *cf_ts_process, *cf_ts_global_object, *cf_ts_microtasks;

static bool cf_ts_exiting;

static double cf_ts_emit_exit(void) {
    CfTsAny *code = cf_ts_node_get(cf_ts_process, "exitCode");
    if (!cf_ts_exiting) {
        cf_ts_exiting = true;
        CfTsAny *status = code ? __cf_ts_any_retain(code) : __cf_ts_any_from_number(0);
        cf_ts_pipe_event(cf_ts_process, "exit", status);
        __cf_ts_any_release(status);
        code = cf_ts_node_get(cf_ts_process, "exitCode");
        cf_ts_exiting = false;
    }
    return code ? __cf_ts_number(code) : 0;
}

static CfTsAny *cf_ts_process_method(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsString *op = method->as.string;
    if (cf_ts_node_equal(op, "exit")) {
        CfTsAny *code = cf_ts_argument(args, 0);
        if (code->tag != CF_TS_UNDEFINED)
            cf_ts_node_field(cf_ts_process, "exitCode", __cf_ts_any_retain(code));
        /* Explicit exit runs synchronous listeners without draining jobs. */
        double status = cf_ts_emit_exit();
        if (!(status >= -2147483648.0 && status <= 2147483647.0) || status != (int)status)
            return cf_ts_type_error("invalid exit code");
        exit((int)status);
    }
    if (cf_ts_node_equal(op, "cwd")) return cf_ts_box_owned_string(cf_ts_path_cwd());
    if (cf_ts_node_equal(op, "getuid")) return __cf_ts_any_from_number(getuid());
    if (cf_ts_node_equal(op, "getgid")) return __cf_ts_any_from_number(getgid());
    if (cf_ts_node_equal(op, "getgroups")) {
        unsigned int groups[128];
        int n = getgroups(128, groups);
        CfTsAny *out = __cf_ts_any_array();
        for (int i = 0; i < n; i++) cf_ts_push_owned(out, __cf_ts_any_from_number(groups[i]));
        return out;
    }
    if (!cf_ts_microtasks) cf_ts_microtasks = __cf_ts_any_array();
    __cf_ts_array_push(cf_ts_microtasks, cf_ts_argument(args, 0));
    return __cf_ts_any_empty(false);
}

static void cf_ts_init_global(void) {
    if (!cf_ts_global_object) {
        cf_ts_global_object = __cf_ts_any_object();
        cf_ts_builtin_method(cf_ts_global_object, "queueMicrotask", cf_ts_process_method);
    }
}

static CfTsAny *cf_ts_read_text_file(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsAny *path = cf_ts_argument(args, 0);
    __cf_ts_guard();
    CfTsAny *value = path->tag == CF_TS_STRING ? cf_ts_read_file(path->as.string, true)
                                              : cf_ts_type_error("expected path string");
    return __cf_ts_finish_async(value);
}

CfTsAny *__cf_ts_process_global(CfTsString *key) {
    cf_ts_init_global();
    if (cf_ts_node_equal(key, "global") || cf_ts_node_equal(key, "globalThis"))
        return __cf_ts_any_retain(cf_ts_global_object);
    if (cf_ts_node_equal(key, "Deno") && !cf_ts_node_get(cf_ts_global_object, "Deno")) {
        CfTsAny *deno = __cf_ts_any_object();
        CfTsAny *argv = cf_ts_process ? cf_ts_node_get(cf_ts_process, "argv") : 0;
        CfTsAny *args = argv ? __cf_ts_any_slice(argv, 2, argv->as.collection->length)
                             : __cf_ts_any_array();
        cf_ts_node_field(deno, "args", args);
        cf_ts_builtin_method(deno, "readTextFile", cf_ts_read_text_file);
        cf_ts_node_field(cf_ts_global_object, "Deno", deno);
    }
    return cf_ts_core_get_property(cf_ts_global_object, key);
}

void __cf_ts_process_init(long long argc, char **argv, CfTsString *platform) {
    CfTsAny *process = cf_ts_process = __cf_ts_any_object();
    __cf_ts_events_init(process);
    CfTsAny *args = __cf_ts_any_array();
    /* Keep program options at index two for native commands as well as JIT.
     * The executable takes the place of both interpreter and script. */
    if (argc > 0) cf_ts_push_owned(args, cf_ts_box_owned_string(cf_ts_node_text(argv[0])));
    for (long long i = 0; i < argc; i++)
        cf_ts_push_owned(args, cf_ts_box_owned_string(cf_ts_node_text(argv[i])));
    cf_ts_node_field(process, "argv", args);
    cf_ts_node_field(process, "stdin", __cf_ts_any_object());
    cf_ts_node_field(process, "platform", __cf_ts_any_from_string(platform));
    CfTsAny *env = __cf_ts_any_object();
#ifdef __APPLE__
    char **environ = *_NSGetEnviron();
#endif
    for (size_t i = 0; environ && environ[i]; i++) {
        const char *entry = environ[i];
        size_t n = 0;
        while (entry[n] && entry[n] != '=') n++;
        if (!entry[n]) continue;
        CfTsString *key = cf_ts_decode_utf8((const unsigned char *)entry, n);
        CfTsAny *value = cf_ts_box_owned_string(cf_ts_node_text(entry+n+1));
        cf_ts_object_put(env, key, value);
        __cf_ts_string_release(key);
        __cf_ts_any_release(value);
    }
    cf_ts_node_field(process, "env", env);
    cf_ts_builtin_method(process, "exit", cf_ts_process_method);
    cf_ts_builtin_method(process, "cwd", cf_ts_process_method);
    cf_ts_builtin_method(process, "getuid", cf_ts_process_method);
    cf_ts_builtin_method(process, "getgid", cf_ts_process_method);
    cf_ts_builtin_method(process, "getgroups", cf_ts_process_method);
    cf_ts_init_global();
    cf_ts_node_field(cf_ts_global_object, "process", process);
}

/* Retain unread bytes across yields, including the LF of a split CRLF.
 * Decode only whole lines so chunk boundaries cannot split a code point. */
static CfTsAny *cf_ts_readline_next(CfTsAny *state, CfTsAny *next, CfTsAny *input) {
    if (state->as.collection->length == 1) return __cf_ts_any_empty(false);
    CfTsAny *chunk = cf_ts_at(state, 0);
    unsigned char *data = (unsigned char *)(chunk + 1);
    size_t pos = (size_t)cf_ts_at(state, 1)->as.number;
    size_t end = (size_t)cf_ts_at(state, 2)->as.number;
    bool cr = cf_ts_at(state, 3)->as.boolean;
    unsigned char *line = 0;
    size_t length = 0, capacity = 0;
    for (;;) {
        if (pos == end) {
            long n = read(0, data, chunk->as.byte_length);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { free(line); return cf_ts_type_error("stdin read failed"); }
            if (!n) {
                if (!length) return __cf_ts_any_empty(false);
                break;
            }
            pos = 0;
            end = (size_t)n;
        }
        unsigned char c = data[pos++];
        if (cr && c == '\n') { cr = false; continue; }
        cr = c == '\r';
        if (cr || c == '\n') {
            __cf_ts_array_push(next, chunk);
            cf_ts_push_owned(next, __cf_ts_any_from_number(pos));
            cf_ts_push_owned(next, __cf_ts_any_from_number(end));
            cf_ts_push_owned(next, __cf_ts_any_from_bool(cr));
            break;
        }
        if (length == capacity) {
            capacity = capacity ? capacity * 2 : 128;
            if (capacity <= length) abort();
            line = realloc(line, capacity);
            if (!line) abort();
        }
        line[length++] = c;
    }
    CfTsString *text = cf_ts_decode_utf8(line, length);
    free(line);
    /* Keep a final unterminated line visible for one iteration. */
    if (!next->as.collection->length) __cf_ts_array_push(next, chunk);
    return cf_ts_box_owned_string(text);
}

static CfTsAny *cf_ts_readline_interface(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsAny *options = cf_ts_argument(args, 0);
    CfTsAny *input = options->tag == CF_TS_OBJECT ? cf_ts_node_get(options, "input") : 0;
    if (!cf_ts_process || !input || input != cf_ts_node_get(cf_ts_process, "stdin"))
        return cf_ts_type_error("readline requires process.stdin");
    CfTsAny *state = __cf_ts_any_array();
    cf_ts_push_owned(state, cf_ts_buffer_new(4096));
    cf_ts_push_owned(state, __cf_ts_any_from_number(0));
    cf_ts_push_owned(state, __cf_ts_any_from_number(0));
    cf_ts_push_owned(state, __cf_ts_any_from_bool(false));
    CfTsAny *it = __cf_ts_generator(cf_ts_readline_next, state);
    __cf_ts_any_release(state);
    return it;
}

static void cf_ts_drain_jobs(void) {
    static bool draining;
    if (draining) return;
    draining = true;
    if (cf_ts_microtasks) {
        for (size_t i = 0; i < cf_ts_microtasks->as.collection->length; i++) {
            CfTsAny *out = cf_ts_apply(cf_ts_at(cf_ts_microtasks, i), __cf_ts_any_empty(false), 0, 0, 0, 0);
            if (out) __cf_ts_any_release(out);
        }
        __cf_ts_any_release(cf_ts_microtasks);
        cf_ts_microtasks = 0;
    }
    draining = false;
}

double __cf_ts_process_exit(void) {
    cf_ts_drain_jobs();
    if (!cf_ts_process) return 0;
    double result = cf_ts_emit_exit();
    __cf_ts_any_release(cf_ts_global_object);
    cf_ts_global_object = cf_ts_process = 0;
    return result;
}

static CfTsAny *cf_ts_bound_call(CfTsAny *info, CfTsAny *self, CfTsAny *args) {
    CfTsAny *target = cf_ts_at(info, 0);
    CfTsAny *receiver = cf_ts_at(info, 1);
    CfTsAny *values = __cf_ts_any_slice(info, 2, info->as.collection->length);
    __cf_ts_array_extend(values, args);
    CfTsAny *result = __cf_ts_invoke(target, receiver, values);
    __cf_ts_any_release(values);
    return result;
}

CfTsAny *__cf_ts_bind(CfTsAny *fn, CfTsAny *args) {
    CfTsAny *info = __cf_ts_any_array();
    __cf_ts_array_push(info, fn);
    __cf_ts_array_extend(info, args);
    if (!args->as.collection->length) __cf_ts_array_push(info, __cf_ts_any_empty(false));
    CfTsAny *bound = __cf_ts_closure(cf_ts_bound_call, info);
    __cf_ts_any_release(info);
    return bound;
}
