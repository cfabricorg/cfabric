/* POSIX operations shared by synchronous, promise and callback exports. */
char *realpath(const char *path, char *out);
char *mkdtemp(char *path);
long pread(int fd, void *data, size_t count, long offset);
long readlink(const char *path, char *out, size_t length);
int rmdir(const char *path);

static int cf_ts_mkdir(char *path, bool recursive) {
    if (!recursive) return mkdir(path, 0777) ? errno : 0;
    for (size_t i = 0; ; i++) {
        char ch = path[i];
        if (!ch || (ch == '/' && i && path[i-1] != '/')) {
            path[i] = 0;
            if (mkdir(path, 0777)) {
                int err = errno;
                struct stat st;
                if (err != EEXIST || stat(path, &st) || !S_ISDIR(st.st_mode)) {
                    path[i] = ch;
                    return err;
                }
            }
            path[i] = ch;
            if (!ch) return 0;
        }
    }
}

static int cf_ts_remove_tree(const char *path, bool recursive) {
    struct stat status;
    if (lstat(path, &status)) return errno;
    if (!S_ISDIR(status.st_mode)) return unlink(path) ? errno : 0;
    if (!recursive) return EISDIR;
    DIR *dir = opendir(path);
    if (!dir) return errno;
    size_t n = 0;
    while (path[n]) n++;
    int err = 0;
    while (!err) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { err = errno; break; }
        const char *name = entry->d_name;
        if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))) continue;
        size_t m = 0;
        while (name[m]) m++;
        char *child = malloc(n+m+2);
        if (!child) abort();
        memcpy(child, path, n);
        child[n] = '/';
        memcpy(child+n+1, name, m+1);
        err = cf_ts_remove_tree(child, true);
        free(child);
    }
    closedir(dir);
    if (!err && rmdir(path)) err = errno;
    return err;
}

static int cf_ts_copy_file(const char *src, const char *dst) {
    struct stat from, to;
    if (stat(src, &from)) return errno;
    if (!stat(dst, &to) && from.st_dev == to.st_dev && from.st_ino == to.st_ino) return 0;
    void *in = fopen(src, "rb");
    if (!in) return errno;
    void *out = fopen(dst, "wb");
    int err = out ? 0 : errno;
    if (out) {
        unsigned char block[8192];
        size_t n;
        while ((n = fread(block, 1, sizeof(block), in))) {
            if (fwrite(block, 1, n, out) != n) { err = errno; break; }
        }
        if (ferror(in)) err = errno;
        if (fclose(out)) err = errno;
        if (!err && chmod(dst, from.st_mode & 0777)) err = errno;
    }
    fclose(in);
    return err;
}

static CfTsAny *cf_ts_pipe_event(CfTsAny *object, const char *event, CfTsAny *value) {
    CfTsAny *name = cf_ts_box_owned_string(cf_ts_node_text(event));
    CfTsAny *args = __cf_ts_any_array();
    if (value) __cf_ts_array_push(args, value);
    __cf_ts_emit(object, name, args);
    __cf_ts_any_release(args);
    __cf_ts_any_release(name);
    return __cf_ts_any_empty(false);
}

static CfTsAny *cf_ts_stream_method(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsAny *arg = cf_ts_argument(args, 0);
    if (cf_ts_node_equal(method->as.string, "push")) {
        bool end = arg->tag == CF_TS_NULL;
        cf_ts_pipe_event(self, end ? "end" : "data", end ? 0 : arg);
        return __cf_ts_any_from_bool(!end);
    }
    if (cf_ts_node_equal(method->as.string, "pipe")) {
        CfTsAny *src = cf_ts_node_get(self, "path");
        CfTsAny *dst = arg->tag == CF_TS_OBJECT ? cf_ts_node_get(arg, "path") : 0;
        if (!src || !dst || src->tag != CF_TS_STRING || dst->tag != CF_TS_STRING)
            return cf_ts_type_error("pipe requires file streams");
        char *from = cf_ts_fs_path(src->as.string), *to = cf_ts_fs_path(dst->as.string);
        int err = cf_ts_copy_file(from, to);
        free(from);
        free(to);
        if (err) return cf_ts_dir_error(src->as.string, "pipe", err);
        cf_ts_pipe_event(arg, "finish", 0);
        cf_ts_pipe_event(self, "end", 0);
        return __cf_ts_any_retain(arg);
    }
    CfTsAny *stream = __cf_ts_any_object();
    __cf_ts_events_init(stream);
    if (arg->tag == CF_TS_STRING) cf_ts_node_field(stream, "path", __cf_ts_any_retain(arg));
    cf_ts_builtin_method(stream, "push", cf_ts_stream_method);
    cf_ts_builtin_method(stream, "pipe", cf_ts_stream_method);
    return stream;
}

/* Read errors must reach the promise or callback instead of exiting. */
static CfTsAny *cf_ts_read_file(CfTsString *name, bool text) {
    char *path = cf_ts_encode_utf8(name, 0);
    if (!path) return cf_ts_type_error("invalid path");
    int err;
    CfTsAny *data = cf_ts_try_read_stream(fopen(path, "rb"), &err);
    free(path);
    if (!data) return cf_ts_dir_error(name, "read", err);
    if (!text) return data;
    CfTsString *result = __cf_ts_buffer_text(data);
    __cf_ts_any_release(data);
    return cf_ts_box_owned_string(result);
}

static CfTsAny *cf_ts_write_file(CfTsString *name, CfTsAny *data, CfTsAny *options) {
    bool obj = options->tag == CF_TS_OBJECT;
    CfTsAny *encoding = obj ? cf_ts_node_get(options, "encoding") : options;
    CfTsAny *mode = obj ? cf_ts_node_get(options, "mode") : 0;
    CfTsAny *flag = obj ? cf_ts_node_get(options, "flag") : 0;
    if (encoding && !__cf_ts_nullish(encoding) && (encoding->tag != CF_TS_STRING ||
        (!cf_ts_node_equal(encoding->as.string, "utf8") && !cf_ts_node_equal(encoding->as.string, "utf-8"))))
        return cf_ts_type_error("unsupported writeFile encoding");
    int flags = O_CREAT | O_WRONLY | O_TRUNC;
    if (flag && flag->tag != CF_TS_UNDEFINED) {
        if (flag->tag != CF_TS_STRING) return cf_ts_type_error("invalid writeFile flag");
        if (cf_ts_node_equal(flag->as.string, "wx")) flags |= O_EXCL;
        else if (cf_ts_node_equal(flag->as.string, "a")) flags = O_CREAT | O_WRONLY | O_APPEND;
        else if (!cf_ts_node_equal(flag->as.string, "w")) return cf_ts_type_error("unsupported writeFile flag");
    }
    int permissions = 0666;
    if (mode && mode->tag != CF_TS_UNDEFINED) {
        if (mode->tag != CF_TS_NUMBER || !(mode->as.number >= 0 && mode->as.number <= 07777) ||
            mode->as.number != (int)mode->as.number) return cf_ts_type_error("invalid file mode");
        permissions = (int)mode->as.number;
    }
    if (data->tag != CF_TS_STRING && data->tag != CF_TS_BUFFER) return cf_ts_type_error("expected string or Buffer");
    char *path = cf_ts_encode_utf8(name, 0);
    if (!path) return cf_ts_type_error("invalid path");
    int fd = open(path, flags, permissions);
    int err = fd < 0 ? errno : 0;
    free(path);
    if (err) return cf_ts_dir_error(name, "open", err);
    size_t length = 0;
    char *bytes;
    if (data->tag == CF_TS_STRING) bytes = cf_ts_encode_utf8(data->as.string, &length);
    else { bytes = (char *)(data + 1); length = data->as.byte_length; }
    size_t offset = 0;
    while (offset < length) {
        long n = write(fd, bytes + offset, length - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { err = n < 0 ? errno : EIO; break; }
        offset += n;
    }
    if (close(fd) && !err) err = errno;
    if (data->tag == CF_TS_STRING) free(bytes);
    return err ? cf_ts_dir_error(name, "write", err) : __cf_ts_any_empty(false);
}

static CfTsAny *cf_ts_fs_call(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsString *op = method->as.string;
    CfTsAny *arg = cf_ts_argument(args, 0), *opt = cf_ts_argument(args, 1);
    if (cf_ts_node_equal(op, "close") || cf_ts_node_equal(op, "closeSync")) {
        if (arg->tag != CF_TS_NUMBER || close((int)arg->as.number)) return cf_ts_type_error("invalid file descriptor");
        if (opt->tag == CF_TS_OBJECT) return cf_ts_apply(opt, __cf_ts_any_empty(false), __cf_ts_any_empty(true), 0, 0, 0);
        return __cf_ts_any_empty(false);
    }
    if (cf_ts_node_equal(op, "readSync")) {
        if (arg->tag != CF_TS_NUMBER || opt->tag != CF_TS_BUFFER) return cf_ts_type_error("expected fd and Buffer");
        CfTsAny *options = cf_ts_argument(args, 2);
        bool obj = options->tag == CF_TS_OBJECT;
        CfTsAny *pos = obj ? cf_ts_node_get(options, "position") : cf_ts_argument(args, 4);
        CfTsAny *off = obj ? cf_ts_node_get(options, "offset") : options;
        CfTsAny *len = obj ? cf_ts_node_get(options, "length") : cf_ts_argument(args, 3);
        size_t offset = off ? cf_ts_offset(off, 0) : 0;
        size_t size = opt->as.byte_length;
        if (offset > size) return cf_ts_type_error("invalid Buffer offset");
        size_t n = len ? cf_ts_offset(len, size-offset) : size-offset;
        if (n > size-offset) return cf_ts_type_error("invalid read size");
        unsigned char *data = (unsigned char *)(opt+1) + offset;
        long count = !pos || __cf_ts_nullish(pos) ? read((int)arg->as.number, data, n)
            : pread((int)arg->as.number, data, n, (long)__cf_ts_number(pos));
        if (count < 0) return cf_ts_type_error("read failed");
        return __cf_ts_any_from_number(count);
    }
    if (arg->tag != CF_TS_STRING) return cf_ts_type_error("expected path string");
    CfTsString *name = arg->as.string;
    if (cf_ts_node_equal(op, "readdir") || cf_ts_node_equal(op, "readdirSync")) return __cf_ts_readdir(name, opt);
    if (cf_ts_node_equal(op, "lstat") || cf_ts_node_equal(op, "lstatSync")) return __cf_ts_stat(name, opt, true);
    if (cf_ts_node_equal(op, "stat") || cf_ts_node_equal(op, "statSync")) return __cf_ts_stat(name, opt, false);
    if (cf_ts_node_equal(op, "existsSync")) return __cf_ts_any_from_bool(__cf_ts_fs_exists(name));
    if (cf_ts_node_equal(op, "writeFile")) return cf_ts_write_file(name, opt, cf_ts_argument(args, 2));
    if (cf_ts_node_equal(op, "access")) {
        double mode = opt->tag == CF_TS_UNDEFINED ? 0 : opt->tag == CF_TS_NUMBER ? opt->as.number : -1;
        if (!(mode >= 0 && mode <= 7) || mode != (int)mode) return cf_ts_type_error("invalid access mode");
        char *path = cf_ts_encode_utf8(name, 0);
        if (!path) return cf_ts_type_error("invalid path");
        int err = access(path, (int)mode) ? errno : 0;
        free(path);
        return err ? cf_ts_dir_error(name, "access", err) : __cf_ts_any_empty(false);
    }
    if (cf_ts_node_equal(op, "readFile")) {
        if (opt->tag == CF_TS_OBJECT)
            opt = cf_ts_node_get(opt, "encoding");
        bool text = opt && !__cf_ts_nullish(opt);
        if (text && (opt->tag != CF_TS_STRING ||
            (!cf_ts_node_equal(opt->as.string, "utf8") && !cf_ts_node_equal(opt->as.string, "utf-8"))))
            return cf_ts_type_error("unsupported readFile encoding");
        return cf_ts_read_file(name, text);
    }
    if (cf_ts_node_equal(op, "readFileSync")) return __cf_ts_fs_read(name);
    if (cf_ts_node_equal(op, "writeFileSync")) { __cf_ts_fs_write(name, opt); return __cf_ts_any_empty(false); }
    char *path = cf_ts_fs_path(name);
    int err = 0;
    bool recursive = opt->tag == CF_TS_OBJECT && cf_ts_option_flag(opt, "recursive");
    bool force = opt->tag == CF_TS_OBJECT && cf_ts_option_flag(opt, "force");
    CfTsAny *result = __cf_ts_any_empty(false);
    if (cf_ts_node_equal(op, "mkdirSync") || cf_ts_node_equal(op, "mkdir")) err = cf_ts_mkdir(path, recursive);
    else if (cf_ts_node_equal(op, "rmSync") || cf_ts_node_equal(op, "rm")) {
        err = cf_ts_remove_tree(path, recursive);
        if (err == ENOENT && force) err = 0;
    } else if (cf_ts_node_equal(op, "unlink") || cf_ts_node_equal(op, "unlinkSync")) {
        if (unlink(path)) err = errno;
    } else if (cf_ts_node_equal(op, "rmdir") || cf_ts_node_equal(op, "rmdirSync")) {
        if (rmdir(path)) err = errno;
    } else if (cf_ts_node_equal(op, "rename") || cf_ts_node_equal(op, "renameSync") || cf_ts_node_equal(op, "copyFileSync")) {
        if (opt->tag != CF_TS_STRING) { free(path); return cf_ts_type_error("expected destination path"); }
        char *dst = cf_ts_fs_path(opt->as.string);
        if (cf_ts_node_equal(op, "copyFileSync")) err = cf_ts_copy_file(path, dst);
        else if (rename(path, dst)) err = errno;
        free(dst);
    } else if (cf_ts_node_equal(op, "chmodSync")) {
        if (chmod(path, (int)__cf_ts_number(opt))) err = errno;
    } else if (cf_ts_node_equal(op, "openSync")) {
        int flags = O_RDONLY;
        if (opt->tag == CF_TS_STRING && cf_ts_node_equal(opt->as.string, "w")) flags = O_WRONLY | O_CREAT | O_TRUNC;
        else if (opt->tag == CF_TS_STRING && cf_ts_node_equal(opt->as.string, "a")) flags = O_WRONLY | O_CREAT | O_APPEND;
        else if (opt->tag == CF_TS_STRING && cf_ts_node_equal(opt->as.string, "r+")) flags = O_RDWR;
        int fd = open(path, flags, 0666);
        if (fd < 0) err = errno;
        else result = __cf_ts_any_from_number(fd);
    } else if (cf_ts_node_equal(op, "realpathSync")) {
        char *resolved = realpath(path, 0);
        if (!resolved) err = errno;
        else { result = cf_ts_box_owned_string(cf_ts_node_text(resolved)); free(resolved); }
    } else if (cf_ts_node_equal(op, "mkdtempSync")) {
        size_t n = 0;
        while (path[n]) n++;
        path = realloc(path, n+7);
        if (!path) abort();
        memcpy(path+n, "XXXXXX", 7);
        if (!mkdtemp(path)) err = errno;
        else result = cf_ts_box_owned_string(cf_ts_node_text(path));
    } else if (cf_ts_node_equal(op, "readlink") || cf_ts_node_equal(op, "readlinkSync")) {
        char dest[4096];
        long n = readlink(path, dest, sizeof(dest));
        if (n < 0) err = errno;
        else result = cf_ts_box_owned_string(cf_ts_decode_utf8((unsigned char *)dest, n));
    } else { free(path); return cf_ts_type_error("unsupported filesystem operation"); }
    free(path);
    if (err) return cf_ts_dir_error(name, "fs", err);
    return result;
}

static CfTsAny *cf_ts_fs_async(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    __cf_ts_guard();
    return __cf_ts_finish_async(cf_ts_fs_call(method, self, args));
}

static CfTsAny *cf_ts_fs_callback(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    size_t count = args->as.collection->length;
    if (count < 2) return cf_ts_type_error("missing fs callback");
    CfTsAny *fn = cf_ts_at(args, count-1);
    __cf_ts_guard();
    CfTsAny *value = cf_ts_fs_call(method, self, args);
    CfTsAny *err = __cf_ts_pending(true) ? __cf_ts_catch() : __cf_ts_any_empty(true);
    CfTsAny *result = cf_ts_apply(fn, __cf_ts_any_empty(false), err, value, 0, 0);
    if (value) __cf_ts_any_release(value);
    __cf_ts_any_release(err);
    if (!result) return 0;
    __cf_ts_any_release(result);
    return __cf_ts_any_empty(false);
}

static CfTsAny *cf_ts_path_method(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsString *op = method->as.string;
    CfTsAny *path = cf_ts_argument(args, 0);
    if (cf_ts_node_equal(op, "join") || cf_ts_node_equal(op, "resolve"))
        return cf_ts_box_owned_string(__cf_ts_path_join(args, cf_ts_node_equal(op, "resolve")));
    if (path->tag != CF_TS_STRING) return cf_ts_type_error("expected a path");
    CfTsString *s = path->as.string;
    if (cf_ts_node_equal(op, "basename")) return cf_ts_box_owned_string(__cf_ts_path_basename(s));
    if (cf_ts_node_equal(op, "dirname")) return cf_ts_box_owned_string(__cf_ts_path_dirname(s));
    if (cf_ts_node_equal(op, "extname")) return cf_ts_box_owned_string(__cf_ts_path_extname(s));
    if (cf_ts_node_equal(op, "isAbsolute")) return __cf_ts_any_from_bool(__cf_ts_path_absolute(s));
    if (cf_ts_node_equal(op, "parse")) return __cf_ts_path_parse(s);
    return cf_ts_box_owned_string(__cf_ts_path_normalize(s));
}

static CfTsAny *cf_ts_fs_module, *cf_ts_fsp_module, *cf_ts_path_module, *cf_ts_stream_module;

static CfTsAny *cf_ts_readline_interface(CfTsAny *method, CfTsAny *self, CfTsAny *args);

CfTsAny *__cf_ts_node_namespace(const CfTsString *name) {
    if (cf_ts_node_equal(name, "node:events")) {
        static CfTsAny *module;
        if (!module) {
            module = __cf_ts_any_object();
            cf_ts_builtin_method(module, "once", cf_ts_event_once);
        }
        return __cf_ts_any_retain(module);
    }
    if (cf_ts_node_equal(name, "node:readline")) {
        static CfTsAny *module;
        if (!module) {
            module = __cf_ts_any_object();
            cf_ts_builtin_method(module, "createInterface", cf_ts_readline_interface);
        }
        return __cf_ts_any_retain(module);
    }
    if (cf_ts_node_equal(name, "node:buffer")) {
        static CfTsAny *module;
        if (!module) {
            module = __cf_ts_any_object();
            CfTsAny *limits = __cf_ts_any_object();
            /* Node 64-bit API limits, independent of available memory. */
            cf_ts_node_field(limits, "MAX_LENGTH", __cf_ts_any_from_number(9007199254740991.0));
            cf_ts_node_field(limits, "MAX_STRING_LENGTH", __cf_ts_any_from_number(536870888));
            cf_ts_node_field(module, "constants", limits);
        }
        return __cf_ts_any_retain(module);
    }
    if (cf_ts_node_equal(name, "node:path")) {
        if (!cf_ts_path_module) {
            const char *names[] = {"join", "resolve", "basename", "dirname", "extname", "isAbsolute", "parse", "normalize", 0};
            cf_ts_path_module = __cf_ts_any_object();
            cf_ts_node_field(cf_ts_path_module, "sep", cf_ts_box_owned_string(cf_ts_node_text("/")));
            cf_ts_node_field(cf_ts_path_module, "delimiter", cf_ts_box_owned_string(cf_ts_node_text(":")));
            for (size_t i = 0; names[i]; i++) cf_ts_builtin_method(cf_ts_path_module, names[i], cf_ts_path_method);
        }
        return __cf_ts_any_retain(cf_ts_path_module);
    }
    if (cf_ts_node_equal(name, "node:stream")) {
        if (!cf_ts_stream_module) {
            cf_ts_stream_module = __cf_ts_any_object();
            cf_ts_builtin_method(cf_ts_stream_module, "Readable", cf_ts_stream_method);
        }
        return __cf_ts_any_retain(cf_ts_stream_module);
    }
    if (!cf_ts_fsp_module) {
        const char *names[] = {"stat", "lstat", "readdir", "mkdir", "rename", "rm", "rmdir", "unlink", "readFile", "access", "writeFile", 0};
        cf_ts_fsp_module = __cf_ts_any_object();
        for (size_t i = 0; names[i]; i++) cf_ts_builtin_method(cf_ts_fsp_module, names[i], cf_ts_fs_async);
    }
    if (cf_ts_node_equal(name, "node:fs/promises")) return __cf_ts_any_retain(cf_ts_fsp_module);
    if (!cf_ts_node_equal(name, "node:fs")) return cf_ts_type_error("unsupported module namespace");
    if (!cf_ts_fs_module) {
        const char *sync[] = {"existsSync", "readFileSync", "writeFileSync", "renameSync", "unlinkSync",
            "statSync", "lstatSync", "readdirSync", "openSync", "readSync", "close", "closeSync",
            "mkdirSync", "mkdtempSync", "rmSync", "rmdirSync", "copyFileSync", "chmodSync", "realpathSync", "readlinkSync", 0};
        const char *cb[] = {"stat", "lstat", "readdir", "readlink", 0};
        cf_ts_fs_module = __cf_ts_any_object();
        for (size_t i = 0; sync[i]; i++) cf_ts_builtin_method(cf_ts_fs_module, sync[i], cf_ts_fs_call);
        for (size_t i = 0; cb[i]; i++) cf_ts_builtin_method(cf_ts_fs_module, cb[i], cf_ts_fs_callback);
        cf_ts_builtin_method(cf_ts_fs_module, "createReadStream", cf_ts_stream_method);
        cf_ts_builtin_method(cf_ts_fs_module, "createWriteStream", cf_ts_stream_method);
        cf_ts_node_field(cf_ts_fs_module, "promises", __cf_ts_any_retain(cf_ts_fsp_module));
    }
    return __cf_ts_any_retain(cf_ts_fs_module);
}
