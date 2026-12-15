/* The first child_process subset is blocking. Capture both descriptors in
 * anonymous files so neither stream can stall a child while the other drains.
 * execSync invokes sh. spawn and spawnSync pass literal arguments to posix_spawnp. */
void *tmpfile(void);
void rewind(void *file);
int fileno(void *file);
int waitpid(int pid, int *status, int options);
int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *actions, const char *path);
#ifdef __APPLE__
char ***_NSGetEnviron(void);
#else
extern char **environ;
#endif
char *strerror(int error);
static char *cf_ts_child_argument(const CfTsString *s) {
    char *text = cf_ts_encode_utf8(s, 0);
    if (!text) cf_ts_core_error("child_process argument contains a null byte");
    return text;
}

static bool cf_ts_node_equal(const CfTsString *s, const char *name) {
    size_t i = 0;
    while (name[i]) {
        if (i == s->length || s->text[i] != name[i]) return false;
        i++;
    }
    return i == s->length;
}

/* Transfer the owned value into the returned object. */
static void cf_ts_node_field(CfTsAny *object, const char *name, CfTsAny *value) {
    CfTsString *key = cf_ts_node_text(name);
    __cf_ts_object_set(object, key, value);
    __cf_ts_string_release(key);
    __cf_ts_any_release(value);
}

static void cf_ts_child_options(const CfTsAny *options, char **cwd, bool *text) {
    if (options->tag == CF_TS_UNDEFINED) return;
    cf_ts_core_expect_tag(options, CF_TS_OBJECT, "child_process options");
    size_t i;
    for (i = 0; i < options->as.collection->length; i++) {
        const CfTsProperty *field = &options->as.collection->entries[i];
        if (field->value->tag == CF_TS_UNDEFINED) continue;
        if (cf_ts_node_equal(field->key, "cwd")) {
            cf_ts_core_expect_tag(field->value, CF_TS_STRING, "cwd string");
            *cwd = cf_ts_child_argument(field->value->as.string);
        } else if (cf_ts_node_equal(field->key, "encoding")) {
            cf_ts_core_expect_tag(field->value, CF_TS_STRING, "encoding string");
            const CfTsString *enc = field->value->as.string;
            *text = cf_ts_node_equal(enc, "utf8") || cf_ts_node_equal(enc, "utf-8");
            if (!*text && !cf_ts_node_equal(enc, "buffer"))
                cf_ts_core_error("child_process only supports utf8 or buffer encoding");
        } else cf_ts_core_error("unsupported child_process option (expected cwd or encoding)");
    }
}

/* Keep all child setup in libc. After fork a JIT mapping may not be
 * executable in the new process. A launch error is distinct from exit 127. */
static int cf_ts_run_program(char **argv, const char *cwd, void *out, void *err, int *status, int *failure) {
    posix_spawn_file_actions_t actions;
    int pid = -1, result, i;
    int fds[3];
    void *input = fopen("/dev/null", "rb");
    if (!input) cf_ts_core_error("cannot set up child stdin");
    fds[0] = fileno(input);
    fds[1] = fileno(out);
    fds[2] = fileno(err);
    int error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        for (i = 0; i < 3 && !error; i++)
            error = posix_spawn_file_actions_adddup2(&actions, fds[i], i);
        for (i = 0; i < 3 && !error; i++) {
            if (fds[i] > 2) error = posix_spawn_file_actions_addclose(&actions, fds[i]);
        }
        if (!error && cwd) error = posix_spawn_file_actions_addchdir_np(&actions, cwd);
#ifdef __APPLE__
        char **environ = *_NSGetEnviron();
#endif
        if (!error) error = posix_spawnp(&pid, argv[0], &actions, 0, argv, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    fclose(input);
    if (error) {
        *failure = error;
        return -1;
    }
    do {
        result = waitpid(pid, status, 0);
    } while (result < 0 && errno == EINTR);
    if (result < 0) cf_ts_core_error("child_process waitpid failed");
    return pid;
}

static CfTsAny *cf_ts_child_output(void *file, bool text) {
    rewind(file);
    CfTsAny *data = cf_ts_read_stream(file, "child_process output");
    if (!text) return data;
    CfTsAny *value = cf_ts_box_owned_string(__cf_ts_buffer_text(data));
    __cf_ts_any_release(data);
    return value;
}

/* Store buffered events separately from enumerable object properties. */
static CfTsAny *cf_ts_event_source(void) {
    CfTsAny *source = __cf_ts_any_object();
    ((TsAggregate *)source)->events = __cf_ts_any_object();
    return source;
}

static CfTsAny *cf_ts_child_stream(CfTsAny *data) {
    CfTsAny *stream = cf_ts_event_source();
    if (data) {
        if ((data->tag == CF_TS_BUFFER && data->as.byte_length) ||
            (data->tag == CF_TS_STRING && data->as.string->length))
            cf_ts_node_field(((TsAggregate *)stream)->events, "data", data);
        else __cf_ts_any_release(data);
    }
    return stream;
}

CfTsAny *__cf_ts_child_event(const CfTsAny *source, const CfTsAny *name) {
    cf_ts_core_expect_tag(source, CF_TS_OBJECT, "child process or stream");
    CfTsAny *events = ((TsAggregate *)source)->events;
    if (!events) cf_ts_core_error("expected a child process or stream");
    return __cf_ts_any_get(events, name);
}

void __cf_ts_child_end(const CfTsAny *source) {
    cf_ts_core_expect_tag(source, CF_TS_OBJECT, "child stdin");
    if (!((TsAggregate *)source)->events) cf_ts_core_error("expected child stdin");
    /* No input was supplied: the child already received EOF. */
}

CfTsAny *__cf_ts_child_run(const CfTsString *command, const CfTsAny *args, const CfTsAny *options,
                           bool shell, bool sync) {
    char *cwd = 0;
    bool text = false;
    size_t count = 0, i;
    if (args->tag == CF_TS_OBJECT && options->tag == CF_TS_UNDEFINED) options = args;
    else if (args->tag != CF_TS_UNDEFINED) {
        cf_ts_core_expect_tag(args, CF_TS_ARRAY, "child argument array");
        count = args->as.collection->length;
    }
    cf_ts_child_options(options, &cwd, &text);
    char **argv = calloc(count + 4, sizeof(char *));
    if (!argv) abort();
    if (shell) {
        argv[0] = "/bin/sh";
        argv[1] = "-c";
        argv[2] = cf_ts_child_argument(command);
    } else {
        argv[0] = cf_ts_child_argument(command);
        for (i = 0; i < count; i++) {
            CfTsAny *arg = args->as.collection->entries[i].value;
            cf_ts_core_expect_tag(arg, CF_TS_STRING, "child argument string");
            argv[i + 1] = cf_ts_child_argument(arg->as.string);
        }
    }
    void *out = tmpfile(), *err = tmpfile();
    if (!out || !err) cf_ts_core_error("cannot capture child output");
    int status = 0, failure = 0;
    int pid = cf_ts_run_program(argv, cwd, out, err, &status, &failure);
    free(cwd);
    if (shell) free(argv[2]);
    else for (i = 0; i <= count; i++) free(argv[i]);
    free(argv);

    int signal = status & 127;
    int code = failure ? -failure : (signal ? 128 + signal : ((status >> 8) & 255));
    CfTsAny *output = cf_ts_child_output(out, text);
    CfTsAny *errors = cf_ts_child_output(err, false);
    if (shell) {
        if (errors->as.byte_length) write(2, errors + 1, errors->as.byte_length);
        if (code) {
            char message[96];
            snprintf(message, sizeof(message), "execSync failed with status %d", code);
            if (!cf_ts_guard_depth) cf_ts_core_error(message);
            CfTsAny *error = __cf_ts_any_object();
            cf_ts_node_field(error, "name", cf_ts_box_owned_string(cf_ts_node_text("Error")));
            cf_ts_node_field(error, "message", cf_ts_box_owned_string(cf_ts_node_text(message)));
            cf_ts_node_field(error, "status", __cf_ts_any_from_number(code));
            cf_ts_node_field(error, "stdout", output);
            cf_ts_node_field(error, "stderr", errors);
            __cf_ts_raise(error, false);
            return 0;
        }
        __cf_ts_any_release(errors);
        return output;
    }
    if (text) {
        CfTsString *s = __cf_ts_buffer_text(errors);
        __cf_ts_any_release(errors);
        errors = cf_ts_box_owned_string(s);
    }
    CfTsAny *result = sync ? __cf_ts_any_object() : cf_ts_event_source();
    CfTsAny *events = sync ? result : ((TsAggregate *)result)->events;
    cf_ts_node_field(result, "pid", __cf_ts_any_from_number(pid));
    if (failure) {
        CfTsAny *error = __cf_ts_any_object();
        cf_ts_node_field(error, "message", cf_ts_box_owned_string(cf_ts_node_text(strerror(failure))));
        cf_ts_node_field(error, "errno", __cf_ts_any_from_number(-failure));
        if (failure == ENOENT)
            cf_ts_node_field(error, "code", cf_ts_box_owned_string(cf_ts_node_text("ENOENT")));
        cf_ts_node_field(events, "error", error);
    }
    if (sync) {
        cf_ts_node_field(result, "status", failure || signal ? __cf_ts_any_empty(true) : __cf_ts_any_from_number(code));
        cf_ts_node_field(result, "stdout", output);
        cf_ts_node_field(result, "stderr", errors);
    } else {
        cf_ts_node_field(result, "stdout", cf_ts_child_stream(output));
        cf_ts_node_field(result, "stderr", cf_ts_child_stream(errors));
        cf_ts_node_field(result, "stdin", cf_ts_child_stream(0));
        cf_ts_node_field(events, "close", signal ? __cf_ts_any_empty(true) : __cf_ts_any_from_number(code));
    }
    return result;
}
